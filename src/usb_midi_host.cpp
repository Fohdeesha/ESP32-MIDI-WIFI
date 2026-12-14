#include "usb_midi_host.h"

#include <Arduino.h>
#include <atomic>
#include <cstdarg>
#include <cstring>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hal/usb_dwc_ll.h"
#include "log_queue.h"
#include "recorder.h"
#include "soc/usb_dwc_struct.h"
#include "usb/usb_host.h"

// USB MIDI 1.0: MIDIStreaming interface is Audio class (1), subclass 3.
// Data moves as 4-byte "USB-MIDI event packets" on a bulk endpoint:
// byte 0 = cable number (high nibble) + Code Index Number, bytes 1-3 = MIDI.
namespace {

constexpr uint8_t USB_CLASS_AUDIO_ = 0x01;
constexpr uint8_t USB_SUBCLASS_MIDI_STREAMING = 0x03;
// Class-specific endpoint descriptor, MS_GENERAL subtype: carries
// bNumEmbMIDIJack, the number of virtual cables on the endpoint it follows.
constexpr uint8_t USB_DESC_CS_ENDPOINT = 0x25;
constexpr uint8_t MS_GENERAL = 0x01;

// Four, not two (1.5.4, bridge audit F-11). Two is the bare minimum that keeps
// one IN transfer pending while the other is serviced, so a single slow service
// pass leaves the endpoint unpolled and the device starts accumulating -- the
// exact condition whose signature (clumps of packets after ~92 ms of silence)
// this file's instrumentation was added to detect. Four costs a few hundred
// bytes of RAM and tolerates a late pass without ever going unpolled.
constexpr int NUM_RX_TRANSFERS = 4;
// More MIDIStreaming interfaces than any real device presents (a multi-port
// interface uses cables, not extra interfaces); alt settings count separately.
constexpr int MAX_MIDI_IFACES = 8;

struct MidiPacket {
    uint8_t b[4];
};

usb_host_client_handle_t s_client = nullptr;
usb_device_handle_t s_device = nullptr;
QueueHandle_t s_queue = nullptr;

uint8_t s_ifaceNum = 0;
uint8_t s_ifaceAlt = 0;
uint8_t s_epIn = 0;   // IN endpoint address; 0 = claimed function is send-only
uint8_t s_epOut = 0;  // OUT endpoint address; 0 = device has no MIDI input
uint16_t s_epOutMps = 64;

// Every MIDIStreaming interface of the attached device, for the web UI picker,
// plus which one the user asked for and which one we ended up claiming. The
// client task writes the list; the web server copies it out under s_textMux.
UsbMidi::IfaceInfo s_ifaceList[MAX_MIDI_IFACES];
uint8_t s_ifaceListCount = 0;
UsbMidi::IfaceInfo s_ifaceScratch[MAX_MIDI_IFACES];  // built here, then published
uint8_t s_prefIface = 0xFF;     // configured bInterfaceNumber, 0xFF = auto
// The claimed interface and alt setting, written together under s_textMux.
uint8_t s_claimedIface = 0xFF;  // 0xFF = nothing claimed
uint8_t s_claimedAlt = 0;
bool s_ifaceFallback = false;   // configured interface absent on this device
// Packets per virtual cable, since attach. The MIDI task is the only writer:
// an attach just asks it to start over, since a memset from the client task
// could land in the middle of its increment and bring an old count back.
uint32_t s_cableRx[16] = {};
volatile bool s_cableRxReset = false;
TaskHandle_t s_clientTask = nullptr;
usb_transfer_t* s_xfers[NUM_RX_TRANSFERS] = {};
usb_transfer_t* s_txXfer = nullptr;
QueueHandle_t s_txQueue = nullptr;
bool s_txInFlight = false;  // touched only from the client task
uint32_t s_attachGen = 0;   // bumped per attach/detach so leaked transfers are ignored
std::atomic<uint32_t> s_txDone{0};
std::atomic<uint32_t> s_txDropped{0};  // MIDI task: packets lost to a full TX queue (post-backpressure)
// Client task: packets in transfers that failed, or stranded in the queue by a
// detach. Separate from s_txDropped because each counter has ONE writer task --
// two tasks read-modify-writing one counter lose increments.
std::atomic<uint32_t> s_txLost{0};
volatile int s_inFlight = 0;
// Health bookkeeping (read from other tasks by healthy()):
// s_rxActive counts IN transfers currently submitted. A transfer that errors
// (or whose resubmit fails) goes idle and is counted OUT -- when all are idle
// the device is deaf even though it still enumerates.
volatile int s_rxActive = 0;
// millis() when the current OUT transfer was submitted; 0 = none in flight.
// A bulk OUT to a working device ACKs in <1 ms, so one sitting for seconds
// means the device's USB controller has stopped servicing us.
volatile uint32_t s_txSubmitMs = 0;

// --- IN-pipeline instrumentation -------------------------------------------
// Measured on a live P1-M: fader messages reach the host in clumps of up to 34
// packets carrying >5 deg of fader travel yet arriving 0.05 ms apart, with ~92
// ms of silence before each clump -- the device is accumulating while nothing
// polls it. These counters separate the two candidate causes:
//   dwell = submit -> complete      (transfer WAS pending; device sent nothing)
//   resub = complete -> next submit (we left the endpoint unpolled)
// A long dwell means the device genuinely produced nothing; a long resub means
// the host starved it. A few adds per transfer, so it stays in permanently --
// it is the only way to tell those apart from outside the device.
volatile uint32_t s_rxSubmitUs[NUM_RX_TRANSFERS] = {};
volatile uint32_t s_rxLastDoneUs = 0;
volatile uint32_t s_rxDwellMaxUs = 0;
volatile uint32_t s_rxResubMaxUs = 0;
volatile uint32_t s_rxGapMaxUs = 0;     // completion -> completion
volatile uint32_t s_rxXferCount = 0;    // completed IN transfers
volatile uint32_t s_rxFullXfers = 0;    // transfers that returned a FULL buffer
volatile uint32_t s_rxMaxPkts = 0;      // most packets ever in one transfer
volatile uint32_t s_rxGapHist[6] = {};  // <1, <2, <5, <10, <50, >=50 ms
volatile uint32_t s_rxErrors = 0;       // IN transfers that errored
volatile uint32_t s_rxRecovered = 0;    // ...of those, resubmitted successfully
volatile uint32_t s_rxRetired = 0;      // taken out of the active set (depth--): parked
                                        // for recovery, or the device went away
volatile uint32_t s_rxQueueDrops = 0;   // packets lost to a full RX queue (MIDI task behind)
// Task woken whenever IN packets are queued (the MIDI task), or null.
std::atomic<TaskHandle_t> s_rxNotify{nullptr};
// Set by resetDiag() in loop(); applied by usbh_client on its next pass so
// loop() never races RMW increments on client-owned counters.
std::atomic<bool> s_diagResetClient{false};
// Guards the 64-bit TX latency sum + count pair for tear-free mean reads.
portMUX_TYPE s_diagMux = portMUX_INITIALIZER_UNLOCKED;

// --- OUT-pipeline instrumentation ------------------------------------------
// healthy() has always been able to say "an OUT transfer has sat unACKed for
// >2 s" -- i.e. WEDGED, after the fact -- but nothing measured the APPROACH to
// that. The device-bound rate ceiling was therefore set from a single observed
// wedge with no visibility into how close normal traffic ran to it.
//
// A bulk OUT to a device that is keeping up completes in well under a
// millisecond. When the device's input buffer fills, its controller NAKs and
// the transfer's submit->complete latency grows -- continuously, long before
// it reaches the 2 s health threshold. So this latency IS the headroom gauge:
//   lat  = submit -> complete   (grows as the device stops draining)
//   qmax = producer-side backlog high-water (1024 = the queue is overflowing)
// Both are a handful of adds per transfer, so they stay in permanently.
//
// These are all WINDOW counters: resetDiag() zeroes them so a measurement run
// describes itself rather than everything since boot. The lifetime totals the
// status page shows (s_txDone / s_txDropped, and the event counts) are
// deliberately NOT part of that -- see resetDiag().
volatile uint32_t s_txSubmitUs = 0;
uint32_t s_txXferCount = 0;             // completed OUT transfers (under s_diagMux with sum)
volatile uint32_t s_txLatMaxUs = 0;     // worst submit->complete
uint64_t s_txLatSumUs = 0;              // /count = mean (64-bit: never wraps)
volatile uint32_t s_txLatHist[6] = {};  // <1, <2, <5, <20, <100, >=100 ms
std::atomic<uint32_t> s_txQueueMax{0};  // high-water TX queue depth (cap 1024)
volatile uint32_t s_txMaxPkts = 0;      // most packets packed into one transfer
volatile uint32_t s_txErrors = 0;       // OUT transfers that did not COMPLETE
volatile uint32_t s_txStalls = 0;       // transfers slower than 100 ms
volatile uint32_t s_txWedges = 0;       // ...of those, slower than the 2 s health limit
// Packets delivered / dropped IN THIS WINDOW. Separate from the lifetime
// s_txDone / s_txDropped precisely so a diagnostic reset cannot rewind the
// figures the status page presents as running totals: those sit beside an
// event count that is not reset, and rewinding one of a pair makes the row
// read as a contradiction.
volatile uint32_t s_txPktsWindow = 0;
std::atomic<uint32_t> s_txDropWindow{0};
volatile uint32_t s_txLostWindow = 0;

// Flags set in the client event callback, acted on in the client task loop
// (descriptor walking + claiming shouldn't run inside the callback).
volatile uint8_t s_pendingAddr = 0;
volatile bool s_pendingGone = false;
volatile bool s_connected = false;
char s_productName[64] = "";

// Human-readable host state for the web UI. Only the client task writes it
// (and begin(), before that task exists), always through setStatus(): format
// into the scratch copy, then publish it under s_textMux, which also guards
// the interface list. The web server copies both out under the same lock.
char s_statusText[192] = "not started";
char s_statusNext[sizeof(s_statusText)];
portMUX_TYPE s_textMux = portMUX_INITIALIZER_UNLOCKED;

void setStatus(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void setStatus(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_statusNext, sizeof(s_statusNext), fmt, ap);
    va_end(ap);
    portENTER_CRITICAL(&s_textMux);
    memcpy(s_statusText, s_statusNext, sizeof(s_statusText));
    portEXIT_CRITICAL(&s_textMux);
}

// Raw + parsed config descriptor of the last attached device, for the web
// UI's debug view. Filled once per attach, before s_connected flips. 4 kB is
// too much to copy under a spinlock, so readers check a generation count
// instead: odd while the client task is writing, bumped again when done.
char s_descDump[4096] = "";
std::atomic<uint32_t> s_descGen{0};

// --- Enumeration recovery (1.7.1) ------------------------------------------
// ESP-IDF 4.4's hub driver makes exactly ONE enumeration attempt per
// connection. If that attempt fails -- a device slow to answer its first
// control transfer, a transient bus error -- it parks the root port in
// HUB_DRIVER_STATE_ROOT_ENUM_FAILED, "waiting for that device to disconnect"
// (components/usb/hub.c), and no client is told anything: the status line
// just read "no device". A bus-powered device gets its disconnect the next
// time it is replugged. A device on its own supply never disconnects by
// itself, so the port stayed dead until the device was power-cycled by hand --
// seen with a P1-M left switched on while the bridge lost power for hours and
// later booted again. Desktop hosts don't show this; they retry enumeration.
//
// So the bridge retries. The DWC core's HPRT.PrtConnSts bit says a device is
// electrically on the port (its D+/D- pull-up is present) whatever the
// stack's state machine thinks, and usb_host_lib_info() says whether anything
// got enumerated. Present-but-not-enumerated past a grace period means the
// attempt failed -- or hangs: 4.4 has no control-transfer timeout, so a
// device that NAKs forever stalls enumeration indefinitely. The retry is to
// disable the port behind the stack's back: the exact register write the
// HCD's own disable command makes, but unrequested, so the HCD reports it as
// a port error. The hub driver's error handling -- the same path an unplug
// takes -- then cleans up whatever the attempt left behind, recovers the port
// and enumerates the still-connected device from scratch. Done only while
// nothing is enumerated, so it cannot disturb a working attachment.
constexpr uint32_t ENUM_GRACE_MS = 5000;       // a healthy attach takes < 1 s
constexpr uint32_t ENUM_RETRY_MAX_MS = 60000;  // backoff ceiling for a hopeless device
constexpr uint32_t ABSENT_SETTLE_MS = 2000;    // gone this long = really unplugged
constexpr uint32_t WATCHDOG_PERIOD_MS = 200;

volatile uint32_t s_enumRetries = 0;  // port-error retries since boot
volatile uint32_t s_lastRetryMs = 0;
// What the port looks like, cached by the client task for the web UI (the
// register itself is only read from the USB tasks).
enum PortState : uint8_t {
    PORT_EMPTY,          // no pull-up on D+/D-: nothing is presenting itself
    PORT_UNENUMERATED,   // a device is there, the stack has not enumerated it
    PORT_RESET_FAILED,   // ...and the port never enabled, so there is no retry
    PORT_NOT_CLAIMED,    // enumerated, but no usable MIDI interface / claim failed
    PORT_ATTACHED,
};
volatile PortState s_portState = PORT_EMPTY;
// Client task only:
uint32_t s_wdLastMs = 0;
uint32_t s_unenumSinceMs = 0;  // present but not enumerated since; 0 = not
uint32_t s_absentSinceMs = 0;  // nothing on the port since; 0 = something is
bool s_absentSettled = false;  // the absence has been acted on
uint8_t s_retryStreak = 0;     // retries since the last success, for backoff
portMUX_TYPE s_hprtMux = portMUX_INITIALIZER_UNLOCKED;

// The HCD's own port-disable write (it spares the other W1C bits), done with
// interrupts off so its ISR can't interleave on this core. Unrequested, it is
// reported as a port error, and the hub driver recovers the port the way it
// recovers from an unplug: anything enumerated is reported gone, and the
// still-connected device is enumerated again from scratch.
void injectPortError() {
    portENTER_CRITICAL(&s_hprtMux);
    usb_dwc_ll_hprt_port_dis(&USB_DWC);
    portEXIT_CRITICAL(&s_hprtMux);
}

// --- Endpoint error recovery (1.7.2) ---------------------------------------
// In IDF 4.4 a transfer error HALTS its pipe (hcd_dwc.c sets
// HCD_PIPE_STATE_HALTED on any channel error), every other transfer pending on
// it comes back CANCELED, and each later submit is refused with
// ESP_ERR_INVALID_STATE until the client calls usb_host_endpoint_clear().
// Nothing did before 1.7.2, so the resubmit-on-error 1.5.3 added could never
// succeed: one transient error left the IN side deaf until a replug, and on
// the OUT side every later packet was dequeued, refused and lost without even
// counting as a drop. Now a transfer that comes back unsuccessful is parked;
// the client pass clears the pipe and resubmits it. What a host-side clear
// cannot lift -- a device that keeps STALLing -- and an OUT transfer the device
// has not accepted for TX_WEDGE_RESET_MS escalate to a port reset
// (injectPortError), i.e. the stack's unplug path and a fresh enumeration.
constexpr uint32_t EP_RETRY_GAP_MS = 20;        // a parked pipe is retried at most this often
constexpr uint8_t EP_ERRORS_TO_RESET = 4;       // errors within EP_ERROR_WINDOW_MS that
constexpr uint32_t EP_ERROR_WINDOW_MS = 2000;   //   mean clearing is not helping
constexpr uint32_t TX_STUCK_MS = 100;           // unaccepted this long: stop waiting on the queue
constexpr uint32_t TX_WEDGE_RESET_MS = 10000;   // unaccepted this long: reset the port
constexpr uint32_t RESET_GAP_MIN_MS = 10000;    // successive resets back off from 10 s
constexpr uint32_t RESET_GAP_MAX_MS = 300000;   //   to 5 min for a device that never settles
constexpr uint32_t RESET_CALM_MS = 60000;       // this long without trouble forgives the backoff
constexpr uint32_t RESET_GONE_TIMEOUT_MS = 5000;  // a reset that never produced DEV_GONE

// Client task only:
bool s_rxParked[NUM_RX_TRANSFERS] = {};  // returned unsuccessful, awaiting resubmit
uint32_t s_rxRetryMs = 0;
uint16_t s_txHeld = 0;          // bytes in s_txXfer a refused submit left for next time
uint32_t s_txRetryMs = 0;
uint32_t s_epErrWindowMs = 0;   // start of the current error window
uint8_t s_epErrCount = 0;
bool s_resetWanted = false;     // escalation requested from a transfer callback
uint32_t s_lastTroubleMs = 0;   // last endpoint error or reset
uint32_t s_lastResetMs = 0;
uint8_t s_resetStreak = 0;      // resets since the last calm period
// Read by other tasks too (healthy() and writePacket() in the MIDI task,
// appendPortDiag() in the web server):
volatile bool s_txHalted = false;     // OUT pipe errored or refused: needs a clear
volatile bool s_resetPending = false; // reset injected, DEV_GONE not seen yet
volatile uint32_t s_epClears = 0;
volatile uint32_t s_portResets = 0;

// --- USB stack error capture (1.7.1) ---------------------------------------
// Why an enumeration failed ("HUB: Bad transfer status 3: CHECK_SHORT_DEV_DESC",
// "HUB: Stage failed: ...") is reported only through ESP_LOGE -- i.e. only on
// the UART, which is not cabled when the bridge is deployed. This core's IDF
// libraries are built with CONFIG_LOG_MAXIMUM_LEVEL = ERROR, so these lines
// are all the stack can say at all; a vprintf hook keeps the USB ones for the
// status page and passes every line on to the UART unchanged.
constexpr int STACK_LOG_RING = 8;
char s_stackLog[STACK_LOG_RING][96];
uint32_t s_stackLogCount = 0;
portMUX_TYPE s_stackLogMux = portMUX_INITIALIZER_UNLOCKED;
vprintf_like_t s_prevVprintf = nullptr;

bool isUsbTag(const char* tag) {
    // The IDF 4.4 usb component: hub.c, usbh.c, usb_host.c, hcd_dwc.c, usb_phy.c.
    static const char* const TAGS[] = {"HUB", "USBH", "USB HOST", "HCD DWC", "usb_phy"};
    for (const char* t : TAGS)
        if (strcmp(tag, t) == 0) return true;
    return false;
}

// Separate, so the line buffer costs stack only on a USB error -- the hook
// itself runs on whichever task logged, the WiFi task included.
__attribute__((noinline)) void keepStackLine(const char* fmt, va_list args) {
    char line[sizeof(s_stackLog[0])];
    vsnprintf(line, sizeof(line), fmt, args);
    line[strcspn(line, "\r\n")] = '\0';
    portENTER_CRITICAL(&s_stackLogMux);
    strcpy(s_stackLog[s_stackLogCount % STACK_LOG_RING], line);
    s_stackLogCount++;
    portEXIT_CRITICAL(&s_stackLogMux);
}

int logHook(const char* fmt, va_list args) {
    // ESP_LOGx formats begin "[optional ANSI color]<L> (%u|%lu) %s: " --
    // timestamp, then tag -- so when the format matches, the second argument
    // IS the tag and is safe to peek at without formatting anything.
    const char* p = fmt;
    if (p && p[0] == '\x1b' && p[1] == '[') {
        const char* m = strchr(p + 2, 'm');
        if (m) p = m + 1;
    }
    const bool isU = p && p[0] && strncmp(p + 1, " (%u) %s: ", 10) == 0;
    const bool isLu = !isU && p && p[0] && strncmp(p + 1, " (%lu) %s: ", 11) == 0;
    if (isU || isLu) {
        va_list peek;
        va_copy(peek, args);
        if (isU) (void)va_arg(peek, unsigned);
        else (void)va_arg(peek, unsigned long);
        const char* tag = va_arg(peek, const char*);
        va_end(peek);
        if (tag && isUsbTag(tag)) {
            va_list copy;
            va_copy(copy, args);
            keepStackLine(fmt, copy);
            va_end(copy);
        }
    }
    return s_prevVprintf ? s_prevVprintf(fmt, args) : vprintf(fmt, args);
}

// Descriptors come from the device and are untrusted. The walkers below only
// check that each one fits inside wTotalLength; these also check that one
// typed INTERFACE / ENDPOINT is long enough to be read as that struct. Before
// 1.7.2 a short endpoint descriptor was read -- and clampFullSpeedMps()
// WRITTEN -- past its end: into the next descriptor's bLength (which then
// hung the IDF's own descriptor walk inside interface_claim, freezing the
// client task) or into the heap block's poison canary.
bool isIfaceDesc(const uint8_t* p) {
    return p[1] == USB_B_DESCRIPTOR_TYPE_INTERFACE && p[0] >= sizeof(usb_intf_desc_t);
}
bool isEpDesc(const uint8_t* p) {
    return p[1] == USB_B_DESCRIPTOR_TYPE_ENDPOINT && p[0] >= sizeof(usb_ep_desc_t);
}

void formatDescriptors(const usb_config_desc_t* cfg) {
    s_descDump[0] = '\0';
    if (!cfg) return;
    size_t off = 0;
    const uint8_t* p = (const uint8_t*)cfg;
    const uint8_t* end = p + cfg->wTotalLength;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end && off < sizeof(s_descDump) - 64) {
        uint8_t len = p[0], type = p[1];
        // Parsed only when long enough to BE what it claims (see isIfaceDesc);
        // a short one falls through to the raw hex below.
        if (isIfaceDesc(p)) {
            const usb_intf_desc_t* id = (const usb_intf_desc_t*)p;
            off += snprintf(s_descDump + off, sizeof(s_descDump) - off,
                            "if %u alt %u class %02x/%02x proto %02x eps %u\n",
                            id->bInterfaceNumber, id->bAlternateSetting, id->bInterfaceClass,
                            id->bInterfaceSubClass, id->bInterfaceProtocol, id->bNumEndpoints);
        } else if (isEpDesc(p)) {
            const usb_ep_desc_t* ed = (const usb_ep_desc_t*)p;
            off += snprintf(s_descDump + off, sizeof(s_descDump) - off,
                            "  ep %02x attr %02x mps %u interval %u\n", ed->bEndpointAddress,
                            ed->bmAttributes, ed->wMaxPacketSize, ed->bInterval);
        } else {
            off += snprintf(s_descDump + off, sizeof(s_descDump) - off, "  type %02x:", type);
            for (int i = 0; i < len && off < sizeof(s_descDump) - 8; i++) {
                off += snprintf(s_descDump + off, sizeof(s_descDump) - off, " %02x", p[i]);
            }
            off += snprintf(s_descDump + off, sizeof(s_descDump) - off, "\n");
        }
        if (off >= sizeof(s_descDump)) off = sizeof(s_descDump) - 1;
        p += len;
    }
}

void dumpDescriptors(const usb_config_desc_t* cfg) {
    const uint32_t g = s_descGen.load(std::memory_order_relaxed);
    s_descGen.store(g + 1, std::memory_order_release);  // odd: being written
    std::atomic_thread_fence(std::memory_order_acq_rel);
    formatDescriptors(cfg);
    s_descGen.store(g + 2, std::memory_order_release);
}

void utf16ToAscii(const usb_str_desc_t* sd, char* out, size_t outLen) {
    size_t n = 0;
    if (sd && sd->bLength >= 2) {  // shorter would make the count below huge
        size_t chars = (sd->bLength - 2) / 2;
        for (size_t i = 0; i < chars && n < outLen - 1; i++) {
            uint16_t c = sd->wData[i];
            out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
        }
    }
    out[n] = '\0';
}

// Index of an RX transfer in s_xfers, or -1. Only used by the instrumentation.
int rxSlot(const usb_transfer_t* xfer) {
    for (int i = 0; i < NUM_RX_TRANSFERS; i++)
        if (s_xfers[i] == xfer) return i;
    return -1;
}

// Counts an endpoint error toward escalation: EP_ERRORS_TO_RESET of them inside
// EP_ERROR_WINDOW_MS mean clearing is not helping (a STALLed endpoint fails
// again the moment it is resubmitted). The client pass acts on the request.
void noteEpError() {
    const uint32_t now = millis();
    s_lastTroubleMs = now;
    if (!s_epErrCount || now - s_epErrWindowMs > EP_ERROR_WINDOW_MS) {
        s_epErrWindowMs = now;
        s_epErrCount = 0;
    }
    if (++s_epErrCount >= EP_ERRORS_TO_RESET) s_resetWanted = true;
}

// Real transfer errors, as opposed to the fallout of one: CANCELED is what the
// stack returns for the siblings it flushed after an error, NO_DEVICE what it
// returns once the device is gone.
bool isEpError(usb_transfer_status_t st) {
    return st != USB_TRANSFER_STATUS_COMPLETED && st != USB_TRANSFER_STATUS_CANCELED &&
           st != USB_TRANSFER_STATUS_NO_DEVICE;
}

void onTransferDone(usb_transfer_t* xfer) {
    if ((uintptr_t)xfer->context != s_attachGen) {
        // Stale transfer leaked by a previous detach that timed out: free it
        // now without touching the current attachment's state.
        usb_host_transfer_free(xfer);
        return;
    }
    s_inFlight--;
    const uint32_t now_us = micros();
    const int slot = rxSlot(xfer);
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED && s_connected) {
        // dwell: how long this transfer sat pending before the device filled it
        if (slot >= 0 && s_rxSubmitUs[slot]) {
            const uint32_t dwell = now_us - s_rxSubmitUs[slot];
            if (dwell > s_rxDwellMaxUs) s_rxDwellMaxUs = dwell;
        }
        // gap: completion-to-completion, the interval the wire actually shows
        if (s_rxLastDoneUs) {
            const uint32_t gap = now_us - s_rxLastDoneUs;
            if (gap > s_rxGapMaxUs) s_rxGapMaxUs = gap;
            const uint32_t ms = gap / 1000;
            s_rxGapHist[ms < 1 ? 0 : ms < 2 ? 1 : ms < 5 ? 2
                                 : ms < 10 ? 3 : ms < 50 ? 4 : 5]++;
        }
        s_rxLastDoneUs = now_us ? now_us : 1;
        s_rxXferCount++;
        const uint32_t pkts = (uint32_t)xfer->actual_num_bytes / 4;
        if (pkts > s_rxMaxPkts) s_rxMaxPkts = pkts;
        // A FULL buffer means the device had at least this much already queued
        // -- the signature of it accumulating between polls.
        if (xfer->actual_num_bytes >= xfer->data_buffer_size) s_rxFullXfers++;
        bool queued = false;
        for (int i = 0; i + 3 < xfer->actual_num_bytes; i += 4) {
            const uint8_t* p = &xfer->data_buffer[i];
            if ((p[0] & 0x0F) == 0) continue;  // CIN 0 = reserved/padding
            MidiPacket pkt;
            memcpy(pkt.b, p, 4);
            // Full queue: drop, never block -- but count it, or a stalled MIDI
            // task silently tearing a SysEx apart could never be seen.
            if (xQueueSend(s_queue, &pkt, 0) == pdTRUE) {
                queued = true;
            } else {
                s_rxQueueDrops++;
            }
        }
        // Wake the MIDI task now rather than at its next 1 ms poll (1.8.0).
        TaskHandle_t notify = s_rxNotify.load(std::memory_order_acquire);
        if (queued && notify) xTaskNotifyGive(notify);
        if (usb_host_transfer_submit(xfer) == ESP_OK) {
            const uint32_t sub_us = micros();
            // resub: how long the endpoint went unpolled by THIS slot
            const uint32_t resub = sub_us - now_us;
            if (resub > s_rxResubMaxUs) s_rxResubMaxUs = resub;
            if (slot >= 0) s_rxSubmitUs[slot] = sub_us ? sub_us : 1;
            s_inFlight++;
            return;
        }
        // Refused: a sibling's error has halted the pipe. Park it with them.
    } else {
        s_rxErrors++;
        if (isEpError(xfer->status)) noteEpError();
        const uint8_t st = (uint8_t)xfer->status;
        Recorder::put(Recorder::USB_STATE, Recorder::USB_RX_ERROR, &st, 1);
    }
    // Out of the active set -- healthy() sees the pipeline shrink -- until the
    // client pass has cleared the pipe and resubmitted it (recoverRx), or
    // detach frees it. A gone device is never resubmitted to.
    s_rxRetired++;
    if (s_rxActive > 0) s_rxActive--;
    if (slot >= 0 && s_connected && xfer->status != USB_TRANSFER_STATUS_NO_DEVICE) {
        s_rxParked[slot] = true;
    }
}

// How often a parked pipe is retried: quickly, unless clearing has already
// been judged hopeless and a port reset is only waiting out its backoff.
uint32_t epRetryGapMs() {
    return s_resetWanted ? 1000 : EP_RETRY_GAP_MS;
}

// Resubmits parked IN transfers once their pipe takes them again. Clearing a
// pipe that is not halted just returns ESP_ERR_INVALID_STATE, so this does not
// need to know which of the two it is facing.
void recoverRx(uint32_t now) {
    bool any = false;
    for (bool p : s_rxParked) any |= p;
    if (!any || !s_connected || now - s_rxRetryMs < epRetryGapMs()) return;
    s_rxRetryMs = now;
    if (usb_host_endpoint_clear(s_device, s_epIn) == ESP_OK) {
        s_epClears++;
        Recorder::put(Recorder::USB_STATE, Recorder::USB_EP_CLEAR, &s_epIn, 1);
    }
    for (int i = 0; i < NUM_RX_TRANSFERS; i++) {
        if (!s_rxParked[i] || !s_xfers[i]) continue;
        if (usb_host_transfer_submit(s_xfers[i]) != ESP_OK) break;  // still refused
        s_rxParked[i] = false;
        const uint32_t sub_us = micros();
        s_rxSubmitUs[i] = sub_us ? sub_us : 1;
        s_inFlight++;
        s_rxActive++;
        s_rxRecovered++;
    }
}

// TX runs entirely in the client task (its loop and transfer callbacks), so
// none of it needs locking; writers only touch the TX queue + unblock.
void serviceTx() {
    if (!s_connected || !s_txXfer || s_txInFlight) return;
    if (s_txHalted) {
        // At most every EP_RETRY_GAP_MS, so a pipe that stays unusable (a
        // device going away) costs a retry per gap, not a busy loop.
        const uint32_t now = millis();
        if (now - s_txRetryMs < epRetryGapMs()) return;
        s_txRetryMs = now;
        if (usb_host_endpoint_clear(s_device, s_epOut) == ESP_OK) {
            s_epClears++;
            Recorder::put(Recorder::USB_STATE, Recorder::USB_EP_CLEAR, &s_epOut, 1);
        }
        s_txHalted = false;  // the submit below says whether that was enough
    }
    // A submit the pipe refused keeps its packets, in order, for next time --
    // until 1.7.2 they were already off the queue and simply vanished.
    int n = s_txHeld;
    if (n == 0) {
        while (n + 4 <= s_epOutMps &&
               xQueueReceive(s_txQueue, s_txXfer->data_buffer + n, 0) == pdTRUE) {
            n += 4;
        }
        if (n == 0) return;
    }
    s_txXfer->num_bytes = n;
    if (usb_host_transfer_submit(s_txXfer) == ESP_OK) {
        s_txHeld = 0;
        s_txInFlight = true;
        const uint32_t nowMs = millis();
        s_txSubmitMs = nowMs ? nowMs : 1;
        s_txSubmitUs = micros();
        if ((uint32_t)(n / 4) > s_txMaxPkts) s_txMaxPkts = n / 4;
        s_inFlight++;
    } else {
        s_txHeld = n;
        s_txHalted = true;  // refused: the pipe is halted (or going away)
    }
}

void onTxDone(usb_transfer_t* xfer) {
    if ((uintptr_t)xfer->context != s_attachGen) {
        usb_host_transfer_free(xfer);
        return;
    }
    s_inFlight--;
    s_txInFlight = false;
    s_txSubmitMs = 0;
    // Every transfer counts, failed ones too: a wedge ends when the port reset
    // fails it, and it is the one these figures exist to show.
    const uint32_t lat = micros() - s_txSubmitUs;
    portENTER_CRITICAL(&s_diagMux);
    s_txXferCount++;
    s_txLatSumUs += lat;
    portEXIT_CRITICAL(&s_diagMux);
    if (lat > s_txLatMaxUs) s_txLatMaxUs = lat;
    s_txLatHist[lat < 1000 ? 0 : lat < 2000 ? 1 : lat < 5000 ? 2
                : lat < 20000              ? 3
                : lat < 100000             ? 4
                                           : 5]++;
    if (lat >= 100000) s_txStalls++;
    if (lat >= 2000000) s_txWedges++;
    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        const uint32_t n = xfer->actual_num_bytes / 4;
        s_txDone.fetch_add(n, std::memory_order_relaxed);
        s_txPktsWindow += n;
        serviceTx();  // keep draining if more queued up meanwhile
        return;
    }
    // The packets of an unsuccessful transfer are gone. Count them, so that
    // "delivered + dropped" still accounts for everything that was written.
    const uint32_t lost = (uint32_t)xfer->num_bytes / 4;
    s_txLost.fetch_add(lost, std::memory_order_relaxed);
    s_txLostWindow += lost;
    s_txErrors++;
    {
        const uint8_t d[2] = {(uint8_t)xfer->status, (uint8_t)(lost < 255 ? lost : 255)};
        Recorder::put(Recorder::USB_STATE, Recorder::USB_TX_ERROR, d, 2);
    }
    if (xfer->status != USB_TRANSFER_STATUS_NO_DEVICE) {
        if (isEpError(xfer->status)) noteEpError();
        s_txHalted = true;  // an error halts the pipe; serviceTx clears it
    }
}

// Walks the active config descriptor and records EVERY MIDIStreaming
// interface (each alternate setting separately) with its bulk/interrupt
// endpoints and declared cable counts. Selection happens afterwards, so the
// web UI can offer whatever the device actually presents rather than the
// firmware silently taking the first thing it sees.
void enumerateMidiIfaces(const usb_config_desc_t* cfg) {
    uint8_t count = 0;
    if (cfg) {
        const uint8_t* p = (const uint8_t*)cfg;
        const uint8_t* end = p + cfg->wTotalLength;
        UsbMidi::IfaceInfo* cur = nullptr;
        bool lastEpWasIn = false;
        while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
            uint8_t type = p[1];
            if (type == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
                cur = nullptr;  // a new interface, even a malformed one, ends the last
                const usb_intf_desc_t* id = (const usb_intf_desc_t*)p;
                if (isIfaceDesc(p) && id->bInterfaceClass == USB_CLASS_AUDIO_ &&
                    id->bInterfaceSubClass == USB_SUBCLASS_MIDI_STREAMING &&
                    count < MAX_MIDI_IFACES) {
                    cur = &s_ifaceScratch[count++];
                    *cur = UsbMidi::IfaceInfo{};
                    cur->num = id->bInterfaceNumber;
                    cur->alt = id->bAlternateSetting;
                }
            } else if (isEpDesc(p) && cur) {
                const usb_ep_desc_t* ed = (const usb_ep_desc_t*)p;
                uint8_t xt = ed->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK;
                // A max packet size of 0 is unusable, and worse: the IDF divides
                // an IN transfer's length by it on submit, a divide-by-zero
                // panic on every boot with such a device attached.
                const bool usable = (ed->wMaxPacketSize & 0x7FF) != 0;
                if (xt == USB_BM_ATTRIBUTES_XFER_BULK || xt == USB_BM_ATTRIBUTES_XFER_INT) {
                    lastEpWasIn = (ed->bEndpointAddress & 0x80) != 0;
                    if (!usable) {
                        // recorded as absent; its cable count below is moot
                    } else if (lastEpWasIn && cur->epIn == 0) {
                        cur->epIn = ed->bEndpointAddress;
                        cur->epInMps = ed->wMaxPacketSize;
                    } else if (!lastEpWasIn && cur->epOut == 0) {
                        cur->epOut = ed->bEndpointAddress;
                        cur->epOutMps = ed->wMaxPacketSize;
                    }
                }
            } else if (type == USB_DESC_CS_ENDPOINT && cur && p[0] >= 4 && p[2] == MS_GENERAL) {
                // Applies to the endpoint descriptor immediately above it.
                if (lastEpWasIn) {
                    cur->inCables = p[3];
                } else {
                    cur->outCables = p[3];
                }
            }
            p += p[0];
        }
    }
    // Publish only once the entries are filled, and in one piece.
    portENTER_CRITICAL(&s_textMux);
    memcpy(s_ifaceList, s_ifaceScratch, sizeof(s_ifaceList));
    s_ifaceListCount = count;
    portEXIT_CRITICAL(&s_textMux);
}

// Index of the first usable interface, optionally restricted to one
// bInterfaceNumber (wantedNum < 0 = any). Pass 1 prefers a setting that can
// receive from the device; pass 2 accepts a send-only (OUT-only) function,
// which is all some devices -- a synth or a display -- ever offer.
int firstUsableIface(int wantedNum) {
    for (int pass = 0; pass < 2; pass++) {
        for (uint8_t i = 0; i < s_ifaceListCount; i++) {
            const UsbMidi::IfaceInfo& f = s_ifaceList[i];
            bool usable = pass == 0 ? f.epIn != 0 : (f.epIn != 0 || f.epOut != 0);
            if (!usable) continue;
            if (wantedNum >= 0 && f.num != (uint8_t)wantedNum) continue;
            return i;
        }
    }
    return -1;
}

// Applies the configured selection, falling back to auto (and saying so) when
// the configured interface isn't on this device -- a stale selection from a
// different device must not leave the bridge silently dead.
int chooseIface() {
    s_ifaceFallback = false;
    int pick = firstUsableIface(s_prefIface == 0xFF ? -1 : s_prefIface);
    if (pick < 0 && s_prefIface != 0xFF) {
        pick = firstUsableIface(-1);
        s_ifaceFallback = pick >= 0;
        if (s_ifaceFallback) {
            LogQueue::printf("[usb] configured interface %u absent -- using %u instead",
                             s_prefIface, s_ifaceList[pick].num);
        }
    }
    return pick;
}

// Points the module's endpoint state at one enumerated interface and allocates
// its transfers. Returns false if neither direction could be prepared.
bool prepareIface(int idx) {
    const UsbMidi::IfaceInfo& f = s_ifaceList[idx];
    s_ifaceNum = f.num;
    s_ifaceAlt = f.alt;
    s_epIn = f.epIn;
    s_epOut = f.epOut;
    s_epOutMps = f.epOutMps ? f.epOutMps : 64;
    if (s_epIn) {
        uint16_t mps = f.epInMps ? f.epInMps : 64;
        for (int i = 0; i < NUM_RX_TRANSFERS; i++) {
            if (!s_xfers[i] && usb_host_transfer_alloc(mps, 0, &s_xfers[i]) != ESP_OK) {
                s_xfers[i] = nullptr;
                continue;
            }
            s_xfers[i]->device_handle = s_device;
            s_xfers[i]->bEndpointAddress = s_epIn;
            s_xfers[i]->num_bytes = mps;
            s_xfers[i]->callback = onTransferDone;
            s_xfers[i]->context = (void*)(uintptr_t)s_attachGen;
        }
        if (!s_xfers[0]) s_epIn = 0;  // out of memory: treat as send-only
    }
    if (s_epOut) {
        if (!s_txXfer && usb_host_transfer_alloc(s_epOutMps, 0, &s_txXfer) != ESP_OK) {
            s_txXfer = nullptr;
            s_epOut = 0;
        } else {
            s_txXfer->device_handle = s_device;
            s_txXfer->bEndpointAddress = s_epOut;
            s_txXfer->callback = onTxDone;
            s_txXfer->context = (void*)(uintptr_t)s_attachGen;
        }
    }
    return s_epIn != 0 || s_epOut != 0;
}

// Empties the device-bound queue, counting what it held -- and the packets a
// refused transfer was holding -- as lost: "delivered + dropped" has to account
// for every packet written, including those a detach strands.
void discardTxQueue() {
    uint32_t n = s_txHeld / 4;
    if (s_txQueue) {
        n += uxQueueMessagesWaiting(s_txQueue);
        xQueueReset(s_txQueue);
    }
    s_txHeld = 0;
    s_txLost.fetch_add(n, std::memory_order_relaxed);
    s_txLostWindow += n;
}

// Frees what prepareIface() allocated and forgets the transfer state. Every
// transfer must be out of flight: detach drains them first, and a failed
// attach never submitted any. Until 1.7.2 the failed-attach paths skipped
// this, and the next attach REUSED the old transfers with their old buffer
// size -- serviceTx() packs up to the new device's OUT MPS into that buffer, a
// heap overflow for a second device with a bigger MPS than the first.
void freeTransfers() {
    for (int i = 0; i < NUM_RX_TRANSFERS; i++) {
        if (s_xfers[i]) {
            usb_host_transfer_free(s_xfers[i]);
            s_xfers[i] = nullptr;
        }
        s_rxParked[i] = false;
    }
    if (s_txXfer) {
        usb_host_transfer_free(s_txXfer);
        s_txXfer = nullptr;
    }
    s_txHeld = 0;
    s_txHalted = false;
}

// The P1-M reports its high-speed bulk MPS (512) even when enumerated at
// full speed (non-compliant; a FS device must report <= 64). The S3 host is
// FS-only, so pipe allocation rejects the claim with ESP_ERR_NOT_SUPPORTED.
// Clamp only Bulk/Interrupt endpoints inside Audio/MIDIStreaming interfaces
// (sparing isochronous audio endpoints on composite interfaces, whose FS MPS
// can legally reach 1023, and preserving zero base MPS so enumerateMidiIfaces
// still rejects broken descriptors).
void clampFullSpeedMps(const usb_config_desc_t* cfg) {
    if (!cfg) return;
    const uint8_t* p = (const uint8_t*)cfg;
    const uint8_t* end = p + cfg->wTotalLength;
    bool inMidi = false;
    while (p + 2 <= end && p[0] >= 2 && p + p[0] <= end) {
        if (p[1] == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            inMidi = false;
            if (isIfaceDesc(p)) {
                const usb_intf_desc_t* id = (const usb_intf_desc_t*)p;
                inMidi = id->bInterfaceClass == USB_CLASS_AUDIO_ &&
                         id->bInterfaceSubClass == USB_SUBCLASS_MIDI_STREAMING;
            }
        } else if (inMidi && isEpDesc(p)) {  // never write past a short descriptor
            usb_ep_desc_t* ed = (usb_ep_desc_t*)const_cast<uint8_t*>(p);
            const uint8_t xt = ed->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK;
            const uint16_t mps = ed->wMaxPacketSize & 0x7FF;
            if ((xt == USB_BM_ATTRIBUTES_XFER_BULK || xt == USB_BM_ATTRIBUTES_XFER_INT) &&
                mps > 64) {
                LogQueue::printf("[usb] ep %02x: clamping bogus MPS %u -> 64",
                                 ed->bEndpointAddress, ed->wMaxPacketSize);
                ed->wMaxPacketSize = 64;
            }
        }
        p += p[0];
    }
}

void attachDevice(uint8_t addr) {
    if (s_device) return;  // single-device bridge; ignore extra plugs
    if (usb_host_device_open(s_client, addr, &s_device) != ESP_OK) {
        LogQueue::printf("[usb] device_open failed");
        setStatus("device seen but open failed");
        s_device = nullptr;
        return;
    }
    s_attachGen++;
    usb_device_info_t info = {};
    const usb_device_desc_t* dd = nullptr;
    if (usb_host_device_info(s_device, &info) == ESP_OK) {
        utf16ToAscii(info.str_desc_product, s_productName, sizeof(s_productName));
    } else {
        s_productName[0] = '\0';
    }
    usb_host_get_device_descriptor(s_device, &dd);
    LogQueue::printf("[usb] device at addr %u: VID %04x PID %04x \"%s\"", addr,
                     dd ? dd->idVendor : 0, dd ? dd->idProduct : 0, s_productName);
    const usb_config_desc_t* cfg = nullptr;
    usb_host_get_active_config_descriptor(s_device, &cfg);
    dumpDescriptors(cfg);       // dump shows the device's original values
    clampFullSpeedMps(cfg);     // ...then sanitize before claiming
    enumerateMidiIfaces(cfg);
    s_cableRxReset = true;  // counts are per-attach (see s_cableRx)

    int pick = chooseIface();
    if (pick < 0 || !prepareIface(pick)) {
        LogQueue::printf("[usb] no usable MIDIStreaming interface -- not a USB MIDI device?");
        setStatus("\"%s\" (%04x:%04x): no MIDI interface", s_productName,
                  dd ? dd->idVendor : 0, dd ? dd->idProduct : 0);
        usb_host_device_close(s_client, s_device);
        s_device = nullptr;
        s_productName[0] = '\0';
        freeTransfers();
        return;
    }
    esp_err_t cerr = usb_host_interface_claim(s_client, s_device, s_ifaceNum, s_ifaceAlt);
    if (cerr != ESP_OK && s_ifaceAlt != 0) {
        // Fall back to alt 0 -- with alt 0's OWN endpoints. Until 1.7.2 the
        // transfers kept pointing at alt N's, which alt 0 need not have:
        // every submit then failed while the status line read "connected".
        int alt0 = -1;
        for (uint8_t i = 0; i < s_ifaceListCount; i++) {
            if (s_ifaceList[i].num == s_ifaceNum && s_ifaceList[i].alt == 0) alt0 = i;
        }
        freeTransfers();
        if (alt0 >= 0 && prepareIface(alt0)) {
            pick = alt0;
            cerr = usb_host_interface_claim(s_client, s_device, s_ifaceNum, 0);
        }
    }
    if (cerr != ESP_OK) {
        LogQueue::printf("[usb] interface_claim failed: %s", esp_err_to_name(cerr));
        setStatus("\"%s\": claim if %u alt %u failed: %s", s_productName, s_ifaceNum,
                  s_ifaceAlt, esp_err_to_name(cerr));
        usb_host_device_close(s_client, s_device);
        s_device = nullptr;
        s_productName[0] = '\0';
        freeTransfers();
        return;
    }
    // A writer that was blocked on a full queue as the last device went away
    // can slip one packet in after detach emptied it -- meant for that
    // device, not this one.
    discardTxQueue();
    s_rxActive = 0;
    // Instrumentation is per-attach, like s_cableRx.
    s_rxLastDoneUs = 0; s_rxDwellMaxUs = 0; s_rxResubMaxUs = 0; s_rxGapMaxUs = 0;
    s_rxXferCount = 0; s_rxFullXfers = 0; s_rxMaxPkts = 0;
    s_rxErrors = 0; s_rxRecovered = 0; s_rxRetired = 0;
    for (auto& h : s_rxGapHist) h = 0;
    for (int i = 0; i < NUM_RX_TRANSFERS; i++) {
        if (s_xfers[i] && usb_host_transfer_submit(s_xfers[i]) == ESP_OK) {
            const uint32_t sub_us = micros();
            s_rxSubmitUs[i] = sub_us ? sub_us : 1;
            s_inFlight++;
            s_rxActive++;
        }
    }
    // Publish connected only once IN transfers are live so healthReason() never
    // observes s_connected == true with s_rxActive == 0.
    s_connected = true;
    portENTER_CRITICAL(&s_textMux);
    s_claimedIface = s_ifaceNum;
    s_claimedAlt = s_ifaceAlt;
    portEXIT_CRITICAL(&s_textMux);
    setStatus("connected: \"%s\" on interface %u%s%s", s_productName, s_ifaceNum,
              s_epIn ? "" : " (device-bound only)",
              s_ifaceFallback ? " -- configured interface absent" : "");
    LogQueue::printf("[usb] MIDI if %u alt %u claimed, IN %02x OUT %02x (%u/%u cables)",
                     s_ifaceNum, s_ifaceAlt, s_epIn, s_epOut, s_ifaceList[pick].inCables,
                     s_ifaceList[pick].outCables);
    {
        const uint16_t vid = dd ? dd->idVendor : 0, pid = dd ? dd->idProduct : 0;
        const uint8_t d[5] = {(uint8_t)vid, (uint8_t)(vid >> 8), (uint8_t)pid,
                              (uint8_t)(pid >> 8), s_ifaceNum};
        Recorder::put(Recorder::USB_STATE, Recorder::USB_ATTACH, d, 5);
    }
}

void detachDevice() {
    s_connected = false;
    Recorder::put(Recorder::USB_STATE, Recorder::USB_DETACH);
    // Let in-flight transfers drain (they complete with NO_DEVICE) before
    // releasing -- their callbacks arrive through handle_events.
    for (int i = 0; i < 20 && s_inFlight > 0; i++) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(50));
    }
    if (s_device) {
        usb_host_interface_release(s_client, s_device, s_ifaceNum);
        usb_host_device_close(s_client, s_device);
        s_device = nullptr;
    }
    if (s_inFlight > 0) {
        // Never seen: a gone device's transfers all come back NO_DEVICE within
        // the drain. Bump s_attachGen so any late completion frees itself
        // without touching the next attachment's counters.
        LogQueue::printf("[usb] %d transfer(s) still in flight at detach -- deferred free",
                         (int)s_inFlight);
        s_attachGen++;
        for (auto& x : s_xfers) x = nullptr;
        s_txXfer = nullptr;
    }
    discardTxQueue();  // before freeTransfers(): it counts the held packets
    freeTransfers();
    s_resetPending = false;  // the reset (if it was one) has done its job
    s_resetWanted = false;
    s_epErrCount = 0;
    s_txInFlight = false;
    s_txSubmitMs = 0;
    s_inFlight = 0;
    s_rxActive = 0;
    s_epIn = 0;
    s_epOut = 0;
    portENTER_CRITICAL(&s_textMux);
    s_claimedIface = 0xFF;
    portEXIT_CRITICAL(&s_textMux);
    s_ifaceFallback = false;
    s_productName[0] = '\0';
    setStatus("host active, no device");
    LogQueue::printf("[usb] device disconnected");
}

void onClientEvent(const usb_host_client_event_msg_t* msg, void* /*arg*/) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        s_pendingAddr = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        if (msg->dev_gone.dev_hdl == s_device) s_pendingGone = true;
    }
}

// Client task, every pass: spots a device that is on the port but never got
// enumerated, and has the hub driver retry it (see "Enumeration recovery"),
// backing off 5 s -> 60 s so a device that can never enumerate isn't hammered.
void enumWatchdog() {
    const uint32_t now = millis();
    if (now - s_wdLastMs < WATCHDOG_PERIOD_MS) return;
    s_wdLastMs = now;
    if (s_device) {
        s_portState = PORT_ATTACHED;
        s_retryStreak = 0;
        s_unenumSinceMs = s_absentSinceMs = 0;
        s_absentSettled = false;
        return;
    }
    usb_dwc_hprt_reg_t hprt;
    hprt.val = USB_DWC.hprt_reg.val;
    if (!hprt.prtconnsts) {
        s_portState = PORT_EMPTY;
        s_unenumSinceMs = 0;
        if (!s_absentSinceMs) s_absentSinceMs = now ? now : 1;
        // Gone for real, not the blip of a port recovery: the next device
        // starts with a fresh backoff, and a "did not enumerate" or "no MIDI
        // interface" line must not outlive the device it described.
        if (!s_absentSettled && now - s_absentSinceMs > ABSENT_SETTLE_MS) {
            s_absentSettled = true;
            s_retryStreak = 0;
            setStatus("host active, no device");
        }
        return;
    }
    s_absentSinceMs = 0;
    s_absentSettled = false;
    usb_host_lib_info_t info;
    if (usb_host_lib_info(&info) != ESP_OK || info.num_devices > 0) {
        // Enumerated, just not ours (no MIDI interface, claim failed). The
        // status line already says why, and a retry would not change it.
        s_portState = PORT_NOT_CLAIMED;
        s_unenumSinceMs = 0;
        return;
    }
    if (!s_unenumSinceMs) {
        s_portState = PORT_UNENUMERATED;
        s_unenumSinceMs = now ? now : 1;
        return;
    }
    uint32_t wait = ENUM_GRACE_MS << (s_retryStreak < 4 ? s_retryStreak : 4);
    if (wait > ENUM_RETRY_MAX_MS) wait = ENUM_RETRY_MAX_MS;
    if (now - s_unenumSinceMs < wait) {
        s_portState = PORT_UNENUMERATED;
        return;
    }
    if (!hprt.prtena) {
        // There this long and the port still isn't enabled: the hub's reset
        // of the device failed, so there is no enabled port for an error to
        // disable and no retry to offer from here (the stack errors say why).
        if (s_portState != PORT_RESET_FAILED) {
            s_portState = PORT_RESET_FAILED;
            setStatus("device on the port, but its USB reset failed -- replug or power-cycle it");
        }
        return;
    }
    s_portState = PORT_UNENUMERATED;
    injectPortError();
    s_enumRetries++;
    Recorder::put(Recorder::USB_STATE, Recorder::USB_ENUM_RETRY);
    s_lastRetryMs = now;
    if (s_retryStreak < 255) s_retryStreak++;
    LogQueue::printf("[usb] device not enumerated for %lu ms -- retrying (#%lu)",
                     (unsigned long)(now - s_unenumSinceMs), (unsigned long)s_enumRetries);
    s_unenumSinceMs = 0;
    setStatus("device on the port did not enumerate -- retrying (retry %lu)",
              (unsigned long)s_enumRetries);
}

// Client pass: turns an escalation -- endpoint errors that clearing does not
// cure, or an OUT transfer the device has not accepted for TX_WEDGE_RESET_MS --
// into a port reset, backing off 10 s, 20 s, ... up to 5 min between resets so
// a device that never recovers is not reset continuously. `now` must be read
// AFTER serviceTx(), which stamps s_txSubmitMs.
void escalate(uint32_t now) {
    if (s_resetPending) {
        // DEV_GONE normally follows within milliseconds, and detach clears
        // this. One that never came must not block every later escalation.
        if (now - s_lastResetMs > RESET_GONE_TIMEOUT_MS) s_resetPending = false;
        return;
    }
    if (!s_connected) return;
    const char* why = nullptr;
    uint8_t cause = 1;  // for the flight recorder: 1 errors persist, 2 TX wedged
    const uint32_t sub = s_txSubmitMs;
    if (s_resetWanted) {
        why = "USB errors persist";
    } else if (sub && (int32_t)(now - sub) > (int32_t)TX_WEDGE_RESET_MS) {
        cause = 2;
        // Signed: a submit stamped after `now` was read is 0 ms old, not
        // 4.3e9 -- read unsigned, that difference reset a healthy device's
        // port whenever the millisecond ticked over mid-pass.
        why = "device stopped accepting MIDI";
    }
    if (!why) {
        // The backoff is forgiven only after RESET_CALM_MS with no trouble at
        // all. Counting from the last reset instead forgave a wedge that simply
        // persisted through the wait, capping the backoff near 60 s.
        if (s_resetStreak && now - s_lastTroubleMs > RESET_CALM_MS) s_resetStreak = 0;
        return;
    }
    s_lastTroubleMs = now;
    if (s_resetStreak) {
        const uint8_t shift = s_resetStreak - 1 < 5 ? s_resetStreak - 1 : 5;
        uint32_t gap = RESET_GAP_MIN_MS << shift;
        if (gap > RESET_GAP_MAX_MS) gap = RESET_GAP_MAX_MS;
        if (now - s_lastResetMs < gap) return;
    }
    s_resetWanted = false;
    s_resetPending = true;
    s_lastResetMs = now;
    s_lastTroubleMs = now;
    if (s_resetStreak < 255) s_resetStreak++;
    s_portResets++;
    Recorder::put(Recorder::USB_STATE, Recorder::USB_PORT_RESET, &cause, 1);
    Recorder::trigger(Recorder::TRIG_USB_RESET);
    injectPortError();
    LogQueue::printf("[usb] %s -- resetting port (#%lu)", why,
                     (unsigned long)s_portResets);
    setStatus("%s -- USB port reset (#%lu)", why, (unsigned long)s_portResets);
}

void applyDiagResetClient() {
    if (!s_diagResetClient.exchange(false, std::memory_order_acq_rel)) return;
    s_rxDwellMaxUs = s_rxResubMaxUs = s_rxGapMaxUs = 0;
    s_rxXferCount = s_rxFullXfers = s_rxMaxPkts = 0;
    s_rxErrors = s_rxRecovered = s_rxRetired = 0;
    s_rxQueueDrops = 0;
    for (auto& h : s_rxGapHist) h = 0;
    portENTER_CRITICAL(&s_diagMux);
    s_txXferCount = 0;
    s_txLatSumUs = 0;
    portEXIT_CRITICAL(&s_diagMux);
    s_txLatMaxUs = 0;
    s_txMaxPkts = 0;
    s_txErrors = s_txStalls = s_txWedges = 0;
    for (auto& h : s_txLatHist) h = 0;
    s_txPktsWindow = s_txLostWindow = 0;
}

// One pass of the client task, separate from the loop so a host-side test can
// step it deterministically.
void clientPass() {
    applyDiagResetClient();
    // Finite timeout as a TX-service backstop; writePacket() also calls
    // usb_host_client_unblock() so queued TX goes out immediately.
    usb_host_client_handle_events(s_client, pdMS_TO_TICKS(50));
    if (s_pendingGone) {
        s_pendingGone = false;
        detachDevice();
    }
    if (s_pendingAddr) {
        uint8_t addr = s_pendingAddr;
        s_pendingAddr = 0;
        attachDevice(addr);
    }
    recoverRx(millis());
    serviceTx();
    escalate(millis());  // after serviceTx(): see escalate()
    enumWatchdog();
}

void clientTask(void*) {
    while (true) clientPass();
}

void daemonTask(void*) {
    while (true) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all();
    }
}

// Recent events, kept for the web UI (serial may be unplugged when the board
// is deployed at the instrument). Written by the MIDI task (readPacket), read
// by the web server under s_ringMux. Since 1.11.0 the rings hold the raw
// 4-byte packets and readers format them: the per-packet snprintf is off the
// forwarding path, and the flight recorder (recorder.h) holds the long history.
constexpr int LOG_RING = 12;
constexpr size_t LOG_LINE = 48;
MidiPacket s_ring[LOG_RING];
uint32_t s_eventCount = 0;
// Same ring for the device-bound direction: with a configurable cable the
// nibble actually stamped on outgoing packets has to be observable, not just
// assumed. Written by the MIDI task too (writePacket), like the RX ring.
MidiPacket s_txRing[LOG_RING];
uint32_t s_txFormatted = 0;
portMUX_TYPE s_ringMux = portMUX_INITIALIZER_UNLOCKED;

// Whether a packet belongs in the recent-events logs: not MIDI clock or Active
// Sensing (they would push everything else out within a second) or a
// reserved CIN.
bool shown(const MidiPacket& p) {
    const uint8_t cin = p.b[0] & 0x0F;
    if (cin < 0x2) return false;
    return !(cin == 0xF && (p.b[1] == 0xF8 || p.b[1] == 0xFE));
}

void ringPut(MidiPacket* ring, uint32_t& count, const MidiPacket& p) {
    portENTER_CRITICAL(&s_ringMux);
    ring[count % LOG_RING] = p;
    count++;
    portEXIT_CRITICAL(&s_ringMux);
}

bool formatPacket(const MidiPacket& p, char* buf, size_t len);

void ringAppend(const MidiPacket* ring, const uint32_t& count, String& out, const char* sep) {
    MidiPacket copy[LOG_RING];
    portENTER_CRITICAL(&s_ringMux);
    memcpy(copy, ring, sizeof(copy));
    const uint32_t total = count;
    portEXIT_CRITICAL(&s_ringMux);
    const uint32_t n = total < LOG_RING ? total : LOG_RING;
    char line[LOG_LINE];
    for (uint32_t i = 0; i < n; i++) {  // oldest first
        if (i) out += sep;
        formatPacket(copy[(total - n + i) % LOG_RING], line, sizeof(line));
        out += line;
    }
}

// Formats one decoded event into buf; returns false for events not worth
// showing (realtime clock/active-sense spam, reserved CINs). The cable number
// is always shown -- which cable a packet is on is the point of the port
// setting, so it must never be implicit.
bool formatPacket(const MidiPacket& p, char* buf, size_t len) {
    uint8_t cable = p.b[0] >> 4;
    uint8_t cin = p.b[0] & 0x0F;
    uint8_t ch = (p.b[1] & 0x0F) + 1;
    char pre[8];
    snprintf(pre, sizeof(pre), "c%u ", cable);
    switch (cin) {
        case 0x8:
            snprintf(buf, len, "%sch%u note off %u vel %u", pre, ch, p.b[2], p.b[3]);
            return true;
        case 0x9:
            snprintf(buf, len, "%sch%u note on %u vel %u", pre, ch, p.b[2], p.b[3]);
            return true;
        case 0xA:
            snprintf(buf, len, "%sch%u poly AT %u = %u", pre, ch, p.b[2], p.b[3]);
            return true;
        case 0xB:
            snprintf(buf, len, "%sch%u cc %u = %u", pre, ch, p.b[2], p.b[3]);
            return true;
        case 0xC:
            snprintf(buf, len, "%sch%u program %u", pre, ch, p.b[2]);
            return true;
        case 0xD:
            snprintf(buf, len, "%sch%u pressure %u", pre, ch, p.b[2]);
            return true;
        case 0xE:
            snprintf(buf, len, "%sch%u pitch %+d", pre, ch, (p.b[2] | (p.b[3] << 7)) - 8192);
            return true;
        case 0xF:
            if (p.b[1] == 0xF8 || p.b[1] == 0xFE) return false;
            snprintf(buf, len, "%srealtime %02x", pre, p.b[1]);
            return true;
        case 0x2:
        case 0x3:
        case 0x4:
        case 0x5:
        case 0x6:
        case 0x7:
            snprintf(buf, len, "%ssys/sysex %02x %02x %02x", pre, p.b[1], p.b[2], p.b[3]);
            return true;
        default:
            return false;
    }
}

}  // namespace

void UsbMidi::begin(uint8_t preferredInterface) {
    s_prefIface = preferredInterface;
    s_queue = xQueueCreate(128, sizeof(MidiPacket));
    // Sized for a busy host's ~10 s full surface re-assert: one burst is
    // 300+ event packets (32 display cells as chunked sysex + every LED,
    // ring, meter and fader), and dropping mid-sysex tears the frame.
    s_txQueue = xQueueCreate(1024, sizeof(MidiPacket));
    // Before the install, so even the first enumeration's errors are kept.
    s_prevVprintf = esp_log_set_vprintf(logHook);
    // Before the client task exists: after that it is setStatus()'s only caller.
    setStatus("host active, no device");

    usb_host_config_t hostCfg = {};
    hostCfg.skip_phy_setup = false;
    hostCfg.intr_flags = ESP_INTR_FLAG_LEVEL1;
    esp_err_t err = usb_host_install(&hostCfg);
    if (err != ESP_OK) {
        Serial.printf("[usb] host install failed: %s\n", esp_err_to_name(err));
        setStatus("host install failed: %s", esp_err_to_name(err));
        return;
    }

    usb_host_client_config_t clientCfg = {};
    clientCfg.is_synchronous = false;
    clientCfg.max_num_event_msg = 5;
    clientCfg.async.client_event_callback = onClientEvent;
    clientCfg.async.callback_arg = nullptr;
    err = usb_host_client_register(&clientCfg, &s_client);
    if (err != ESP_OK) {
        Serial.printf("[usb] client register failed: %s\n", esp_err_to_name(err));
        setStatus("client register failed: %s", esp_err_to_name(err));
        return;
    }

    // Above loopTask (prio 1) so MIDI IN transfers get serviced promptly,
    // on core 1 to stay clear of the WiFi stack on core 0. The daemon gets
    // 5 kB rather than 4: the hub driver's error logs run on it, and those
    // are now also formatted into the status page's ring (keepStackLine).
    xTaskCreatePinnedToCore(daemonTask, "usbh_daemon", 5120, nullptr, 5, nullptr, 1);
    xTaskCreatePinnedToCore(clientTask, "usbh_client", 4096, nullptr, 5, &s_clientTask, 1);
    Serial.println("[usb] host mode active, waiting for device on OTG port");
}

uint32_t UsbMidi::clientStackFree() {
    return s_clientTask ? uxTaskGetStackHighWaterMark(s_clientTask) : 0;
}

bool UsbMidi::readPacket(uint8_t out[4]) {
    if (!s_queue) return false;
    if (s_cableRxReset) {
        s_cableRxReset = false;
        memset(s_cableRx, 0, sizeof(s_cableRx));
    }
    MidiPacket pkt;
    if (xQueueReceive(s_queue, &pkt, 0) != pdTRUE) return false;
    s_cableRx[pkt.b[0] >> 4]++;
    // Deliberately NOT logged to Serial: this is the per-event USB->RTP
    // forwarding path, and Arduino-ESP32 gives HardwareSerial no TX ring
    // (_txBufferSize = 0), so every printf blocks at wire rate once the
    // 128-byte FIFO fills -- ~2 ms per event at 115200. A moving fader emits
    // >100 events/s, so the log alone cost ~25% of the loop. The web status
    // page's event ring is the diagnostic, and it is free. (The flight
    // recorder's USB_IN record is written by MidiBridge::tick(), which knows
    // what became of the packet.)
    if (shown(pkt)) ringPut(s_ring, s_eventCount, pkt);
    memcpy(out, pkt.b, 4);
    return true;
}

void UsbMidi::setRxNotify(TaskHandle_t task) {
    s_rxNotify.store(task, std::memory_order_release);
}

bool UsbMidi::writePacket(const uint8_t pkt[4]) {
    if (!s_connected || !s_epOut || !s_txQueue) {
        // Nothing to send to (a replug, a port reset): the recorder still
        // shows what was lost.
        Recorder::putPacket(Recorder::USB_OUT, 0, pkt);
        return false;
    }
    // Brief backpressure instead of an instant drop: a packet lost mid-sysex
    // desyncs the P1-M's display parser, and the client task drains the queue
    // continuously (a full-speed bulk transfer carries 16 packets per ms), so
    // 20 ms is enough to ride out any burst the RTP side can produce.
    // But only while the device is taking packets at all. With the OUT side
    // stuck -- a transfer unaccepted for TX_STUCK_MS, a halted pipe, a reset
    // on its way -- the queue never drains and each wait would stall the MIDI
    // task 20 ms per packet (blankSurface() alone writes ~270): drop at once.
    const uint32_t sub = s_txSubmitMs;
    const bool stuck = s_txHalted || s_resetPending || (sub && millis() - sub > TX_STUCK_MS);
    if (xQueueSend(s_txQueue, pkt, stuck ? 0 : pdMS_TO_TICKS(20)) != pdTRUE) {
        s_txDropped.fetch_add(1, std::memory_order_relaxed);
        s_txDropWindow.fetch_add(1, std::memory_order_relaxed);
        Recorder::putPacket(Recorder::USB_OUT, 0, pkt);
        return false;
    }
    // What actually went toward the device (1.11.0), the view that settled
    // the 1.6.3 velocity-0 bug.
    Recorder::putPacket(Recorder::USB_OUT, Recorder::OUT_QUEUED, pkt);
    // Producer-side backlog. Rising above a handful means the device is not
    // draining as fast as the network is filling -- the earliest warning that
    // the offered rate has passed what this surface can absorb, and it appears
    // long before the 20 ms backpressure wait starts costing drops.
    {
        const uint32_t depth = uxQueueMessagesWaiting(s_txQueue);
        uint32_t prev = s_txQueueMax.load(std::memory_order_relaxed);
        while (depth > prev &&
               !s_txQueueMax.compare_exchange_weak(prev, depth, std::memory_order_relaxed)) {
        }
    }
    MidiPacket rec;
    memcpy(rec.b, pkt, 4);
    if (shown(rec)) ringPut(s_txRing, s_txFormatted, rec);
    usb_host_client_unblock(s_client);  // wake the client task to send now
    return true;
}

uint32_t UsbMidi::txDropCount() {
    return s_txDropped.load(std::memory_order_relaxed) + s_txLost.load(std::memory_order_relaxed);
}

uint32_t UsbMidi::txPacketCount() {
    return s_txDone.load(std::memory_order_relaxed);
}

bool UsbMidi::deviceConnected() {
    return s_connected;
}

bool UsbMidi::healthy() {
    return healthReason() == 0;
}

uint8_t UsbMidi::healthReason() {
    if (!s_connected) return 1;
    if (s_resetPending) return 2;
    // Only meaningful when the claimed function can receive at all: an
    // OUT-only device has no IN pipeline to judge, and demanding one would
    // permanently suppress the heartbeat for it.
    if (s_epIn && s_rxActive <= 0) return 3;  // IN pipeline errored idle: deaf device
    if (s_txHalted) return 4;  // OUT pipe errored; recovery not through yet
    const uint32_t sub = s_txSubmitMs;
    if (sub != 0 && millis() - sub > 2000) return 5;  // OUT unACKed: wedged
    return 0;
}

const char* UsbMidi::healthReasonName(uint8_t reason) {
    switch (reason) {
        case 0: return "healthy";
        case 1: return "no device";
        case 2: return "port reset pending";
        case 3: return "IN pipeline dead";
        case 4: return "OUT pipe halted";
        case 5: return "OUT transfer unacknowledged over 2 s";
        default: return "?";
    }
}

uint8_t UsbMidi::ifaceCount() {
    return s_ifaceListCount;
}

bool UsbMidi::ifaceAt(uint8_t i, IfaceInfo& out) {
    bool ok = false;
    portENTER_CRITICAL(&s_textMux);
    if (i < s_ifaceListCount) {
        out = s_ifaceList[i];
        ok = true;
    }
    portEXIT_CRITICAL(&s_textMux);
    return ok;
}

uint8_t UsbMidi::claimedInterface() {
    return s_claimedIface;
}

bool UsbMidi::claimedInterfaceInfo(IfaceInfo& out) {
    bool ok = false;
    portENTER_CRITICAL(&s_textMux);
    for (uint8_t i = 0; s_claimedIface != 0xFF && i < s_ifaceListCount; i++) {
        if (s_ifaceList[i].num == s_claimedIface && s_ifaceList[i].alt == s_claimedAlt) {
            out = s_ifaceList[i];
            ok = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_textMux);
    return ok;
}

bool UsbMidi::interfaceFellBack() {
    return s_ifaceFallback;
}

uint32_t UsbMidi::cableRxCount(uint8_t cable) {
    return cable < 16 ? s_cableRx[cable] : 0;
}

String UsbMidi::statusText() {
    char copy[sizeof(s_statusText)];
    portENTER_CRITICAL(&s_textMux);
    memcpy(copy, s_statusText, sizeof(copy));
    portEXIT_CRITICAL(&s_textMux);
    return String(copy);
}

uint32_t UsbMidi::eventCount() {
    return s_eventCount;
}

String UsbMidi::descriptorDump() {
    // Seqlock read (see s_descGen). The writer runs at a higher priority on
    // this same core, so a copy it interrupts is simply taken again.
    for (int tries = 0; tries < 4; tries++) {
        const uint32_t gen = s_descGen.load(std::memory_order_acquire);
        if (gen & 1) {
            vTaskDelay(1);
            continue;
        }
        String copy(s_descDump);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s_descGen.load(std::memory_order_acquire) == gen) return copy;
    }
    return String();
}

uint32_t UsbMidi::descriptorVersion() {
    // The generation alone: odd mid-write, so the page sees a change and
    // fetches again once the writer is done. A torn read of the first byte
    // only decides whether the log shows for one poll.
    const uint32_t gen = s_descGen.load(std::memory_order_acquire);
    return s_descDump[0] ? gen : 0;
}

void UsbMidi::appendRxDiag(String& out) {
    // Room for every counter at its full 10 digits (1.10.0: 360 could cut
    // the last fields off after very long uptimes).
    char buf[448];
    // One snapshot each: the count is volatile and an attach on the client
    // task can zero it between a zero test and the division that trusts it.
    const uint32_t xfers = s_rxXferCount;
    const uint32_t full = s_rxFullXfers;
    snprintf(buf, sizeof(buf),
             "transfers=%lu full=%lu (%lu%%) maxpkts=%lu | dwell_max=%lu ms "
             "resub_max=%lu us gap_max=%lu ms | gaps <1ms:%lu <2:%lu <5:%lu "
             "<10:%lu <50:%lu >=50:%lu | err=%lu recovered=%lu retired=%lu "
             "| depth %d/%d qdrop=%lu",
             (unsigned long)xfers, (unsigned long)full,
             (unsigned long)(xfers ? (uint64_t)full * 100 / xfers : 0),
             (unsigned long)s_rxMaxPkts,
             (unsigned long)(s_rxDwellMaxUs / 1000),
             (unsigned long)s_rxResubMaxUs,
             (unsigned long)(s_rxGapMaxUs / 1000),
             (unsigned long)s_rxGapHist[0], (unsigned long)s_rxGapHist[1],
             (unsigned long)s_rxGapHist[2], (unsigned long)s_rxGapHist[3],
             (unsigned long)s_rxGapHist[4], (unsigned long)s_rxGapHist[5],
             (unsigned long)s_rxErrors, (unsigned long)s_rxRecovered,
             (unsigned long)s_rxRetired, s_rxActive, NUM_RX_TRANSFERS,
             (unsigned long)s_rxQueueDrops);
    out += buf;
}

void UsbMidi::appendTxDiag(String& out) {
    char buf[448];  // as appendRxDiag
    portENTER_CRITICAL(&s_diagMux);
    const uint32_t n = s_txXferCount;
    const uint64_t latSum = s_txLatSumUs;
    portEXIT_CRITICAL(&s_diagMux);
    snprintf(buf, sizeof(buf),
             "transfers=%lu pkts=%lu drops=%lu maxpkts=%lu | lat_mean=%lu us "
             "lat_max=%lu ms | lat <1ms:%lu <2:%lu <5:%lu <20:%lu <100:%lu "
             ">=100:%lu | qmax=%lu/1024 stalls=%lu wedges=%lu err=%lu",
             (unsigned long)n, (unsigned long)s_txPktsWindow,
             (unsigned long)(s_txDropWindow.load(std::memory_order_relaxed) + s_txLostWindow),
             (unsigned long)s_txMaxPkts,
             (unsigned long)(n ? latSum / n : 0),
             (unsigned long)(s_txLatMaxUs / 1000), (unsigned long)s_txLatHist[0],
             (unsigned long)s_txLatHist[1], (unsigned long)s_txLatHist[2],
             (unsigned long)s_txLatHist[3], (unsigned long)s_txLatHist[4],
             (unsigned long)s_txLatHist[5],
             (unsigned long)s_txQueueMax.load(std::memory_order_relaxed),
             (unsigned long)s_txStalls, (unsigned long)s_txWedges,
             (unsigned long)s_txErrors);
    out += buf;
}

void UsbMidi::resetDiag() {
    // Client-owned counters are zeroed by usbh_client on its next pass
    // (applyDiagResetClient) so loop() never races RMW increments.
    s_diagResetClient.store(true, std::memory_order_release);
    s_txDropWindow.store(0, std::memory_order_relaxed);
    s_txQueueMax.store(0, std::memory_order_relaxed);
    if (s_client) usb_host_client_unblock(s_client);
    // NOT reset, deliberately: s_txDone / s_txDropped and the event counts are
    // the running totals the status page presents. Zeroing them here (as this
    // did until 1.6.2) silently rewound "packets delivered" and "dropped" while
    // the event count beside them kept counting, so one diagnostic reset left
    // that row self-contradictory. The window equivalents above serve the
    // measurement need without touching what the page reports as lifetime.
}

void UsbMidi::appendRecentEvents(String& out, const char* sep) {
    ringAppend(s_ring, s_eventCount, out, sep);
}

void UsbMidi::appendRecentTxEvents(String& out, const char* sep) {
    ringAppend(s_txRing, s_txFormatted, out, sep);
}

uint32_t UsbMidi::txFormattedCount() {
    return s_txFormatted;
}

uint32_t UsbMidi::enumRetryCount() {
    return s_enumRetries;
}

void UsbMidi::appendPortDiag(String& out) {
    static const char* const NAMES[] = {
        "no device detected", "device detected, not enumerated",
        "device detected, port reset failed", "enumerated, not claimed", "attached"};
    char buf[192];
    int n = snprintf(buf, sizeof(buf), "%s | enum_retries=%lu", NAMES[s_portState],
                     (unsigned long)s_enumRetries);
    if (s_enumRetries && n > 0 && n < (int)sizeof(buf)) {
        n += snprintf(buf + n, sizeof(buf) - n, " (last %lu s ago)",
                      (unsigned long)((millis() - s_lastRetryMs) / 1000));
    }
    // Endpoint recovery (1.7.2): pipe clears, and the port resets they
    // escalated to -- otherwise visible only in a status line that the
    // re-attach overwrites within a second.
    if (n > 0 && n < (int)sizeof(buf)) {
        snprintf(buf + n, sizeof(buf) - n, " ep_clears=%lu port_resets=%lu",
                 (unsigned long)s_epClears, (unsigned long)s_portResets);
    }
    out += buf;
}

uint32_t UsbMidi::stackLogCount() {
    return s_stackLogCount;
}

void UsbMidi::appendStackLog(String& out, const char* sep) {
    // Snapshot under the lock (the hook writes from other tasks), then build
    // the String outside it -- no allocation inside a critical section.
    char copy[STACK_LOG_RING][sizeof(s_stackLog[0])];
    portENTER_CRITICAL(&s_stackLogMux);
    const uint32_t count = s_stackLogCount;
    memcpy(copy, s_stackLog, sizeof(copy));
    portEXIT_CRITICAL(&s_stackLogMux);
    const uint32_t n = count < STACK_LOG_RING ? count : STACK_LOG_RING;
    for (uint32_t i = 0; i < n; i++) {  // oldest first
        if (i) out += sep;
        out += copy[(count - n + i) % STACK_LOG_RING];
    }
}
