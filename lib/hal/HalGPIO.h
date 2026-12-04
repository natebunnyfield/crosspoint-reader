#pragma once

#include <Arduino.h>
#include <InputManager.h>

#include <string>

// A STABLE 64-bit key for a book, from its path.
//
// FNV-1a, spelled out here rather than borrowed, because determinism across
// builds is the whole point: std::hash<std::string> is implementation-defined
// and libc++ and libstdc++ disagree, so a desktop simulator build and an iOS
// build of the same book would key differently. Twelve lines is cheaper than
// that class of bug. Used for HalGPIO::publishReaderPageIdentity below.
//
// MIRRORED in the simulator's own src/HalGPIO.h, which shadows this header on a
// simulator build. The two must agree byte for byte, and the shared guard macro
// keeps a translation unit that sees both from redefining it.
#ifndef CROSSPOINT_READER_BOOK_KEY
#define CROSSPOINT_READER_BOOK_KEY
inline uint64_t readerBookKey(const std::string& path) {
  uint64_t h = 1469598103934665603ull;  // FNV offset basis
  for (const char c : path) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
    h *= 1099511628211ull;  // FNV prime
  }
  return h;
}
#endif

// Display SPI pins (custom pins for XteinkX4, not hardware SPI defaults)
#define EPD_SCLK 8   // SPI Clock
#define EPD_MOSI 10  // SPI MOSI (Master Out Slave In)
#define EPD_CS 21    // Chip Select
#define EPD_DC 4     // Data/Command
#define EPD_RST 5    // Reset
#define EPD_BUSY 6   // Busy

#define SPI_MISO 7  // SPI MISO, shared between SD card and display (Master In Slave Out)

#define BAT_GPIO0 0  // Battery voltage

#define UART0_RXD 20  // Used for USB connection detection

// Xteink X3 Hardware
#define X3_I2C_SDA 20
#define X3_I2C_SCL 0
#define X3_I2C_FREQ 400000

// TI BQ27220 Fuel gauge I2C
#define I2C_ADDR_BQ27220 0x55  // Fuel gauge I2C address
#define BQ27220_SOC_REG 0x2C   // StateOfCharge() command code (%)
#define BQ27220_CUR_REG 0x0C   // Current() command code (signed mA)
#define BQ27220_VOLT_REG 0x08  // Voltage() command code (mV)

// Analog DS3231 RTC I2C
#define I2C_ADDR_DS3231 0x68  // RTC I2C address
#define DS3231_SEC_REG 0x00   // Seconds command code (BCD)

// QST QMI8658 IMU I2C
#define I2C_ADDR_QMI8658 0x6B        // IMU I2C address
#define I2C_ADDR_QMI8658_ALT 0x6A    // IMU I2C fallback address
#define QMI8658_WHO_AM_I_REG 0x00    // WHO_AM_I command code
#define QMI8658_WHO_AM_I_VALUE 0x05  // WHO_AM_I expected value

// One word's rect in the read-aloud capture (see the channel note inside the
// class). Namespace scope, not a member, because the simulator defines the
// identical POD at namespace scope in its src/ReadAloudChannel.h and the
// capture code in the reader references it unqualified — the two definitions
// must stay field-identical. Coordinates are logical portrait panel pixels;
// byteOffset/byteLen index the published UTF-8 page text; a word the layout
// wrapped across lines publishes one rect per visual fragment, all sharing
// the word's range.
struct ReadAloudWordRect {
  uint16_t x, y, w, h;
  uint32_t byteOffset;
  uint16_t byteLen;
};

#ifndef CROSSPOINT_READING_PAGE_SAMPLE
#define CROSSPOINT_READING_PAGE_SAMPLE
struct ReadingPageSample {
  // WHICH PAGE. Same tuple publishReaderPageIdentity carries, and it must be
  // computed the same way -- readerBookKey(), never std::hash.
  uint64_t bookKey = 0;
  int32_t spineIndex = 0;
  int32_t pageInSpine = 0;
  // "epub" / "txt" / "xtc". A literal with static lifetime, never owned.
  const char* format = "";

  // HOW MUCH TEXT WAS ON IT. words counts non-blank tokens, chars their UTF-8
  // bytes, lines the PageLine elements that carried any. A reader that cannot
  // count (TXT, XTC -- no laid-out Page to walk) publishes 0/0/0, which the
  // analysis reads as "no denominator" and excludes from every rate rather
  // than treating as an empty page.
  uint32_t words = 0;
  uint32_t chars = 0;
  uint32_t lines = 0;

  // WHAT IT WAS SET TO. Typography only: the host owns its own dials (palette,
  // render scale, polarity) and adds them on its side, so nothing display-side
  // is plumbed through here.
  const char* fontFamily = "";  // SETTINGS.sdFontFamilyName, or "" for built-in
  uint8_t fontPointSize = 0;    // resolved pt for the active family + slot
  uint8_t fontSizeSlot = 0;     // XXS/XS/S/M/L/XL, the persisted truth
  uint8_t lineSpacing = 0;      // CrossPointSettings::LINE_COMPRESSION slot, 0%..+75% of font size
  uint8_t lineGridEnabled = 0;
  uint8_t justifyThresholdChars = 0;
  uint8_t ligaturesEnabled = 0;
  const char* ligaturesOff = "";  // the comma-separated per-pair spec
  uint8_t lineBreakMode = 0;      // SETTINGS.hyphenationEnabled
  uint8_t screenMargin = 0;
};
#endif

class HalGPIO {
  // No `#if CROSSPOINT_EMULATED == 0` around this. The macro is DEFINED
  // NOWHERE -- not in any platformio.ini, CMakeLists, header or script -- so
  // the guard evaluated 0 == 0 and was true on every build there has ever
  // been. Removed 2026-08-25; it was vestigial and, worse, it read like a
  // working device/simulator switch, which is exactly the mistake
  // EpubReaderActivity.cpp's note at the SIMULATOR check warns about. The
  // switch is `SIMULATOR`.
  InputManager inputMgr;

#if FREEINK_DEVICE_PICCO
  bool keyboardTouch = false;  // see setKeyboardTouch()
  // injectButtonTap(): this frame's synthesized press edges and their level,
  // and the release edges they become on the next update().
  uint8_t synthPressed = 0;
  uint8_t synthHeld = 0;
  uint8_t synthReleased = 0;
  unsigned long synthPressedAt = 0;
#endif

  bool lastUsbConnected = false;
  bool usbStateChanged = false;
  unsigned long usbLastPollMs = 0;
  bool usbElectricalConnected = false;  // last result of the per-device electrical/charge check

  // X3 USB detection is a BQ27220 I2C read (~0.3-1 ms of awake CPU per call);
  // polled every loop it costs a few percent of the light-sleep idle floor for
  // nothing. At >=1 s intervals the energy cost is unmeasurable (~µC/s), so 1 s
  // is chosen for prompt plug/unplug UX (battery icon, light-sleep USB guard /
  // CDC recovery). X4 detection is a single digitalRead and stays per-loop.
  //
  // 200 ms since 2026-11-08 (was 1000): this check is also the light-sleep USB
  // guard on the X3 and the Picco, and for up to a whole poll after a cable goes
  // in the device kept napping in 20-50 ms slices, each one cutting the USB link
  // mid-enumeration. Upstream withdrew its light sleep over freezes on USB
  // plug-in (#3077, which this fork declined: docs/fork-sync.md, "light sleep");
  // the owner's ruling kept it and asked for this guard. ~0.3-1 ms of I2C every
  // 200 ms is still well under 1% of the idle floor.
  static constexpr unsigned long USB_POLL_X3_MS = 200;
  // After USB was last seen, light sleep stays off this long: a cable going in
  // or out bounces (power before data, a link that re-enumerates), and napping
  // into that bounce is the plug-in path upstream's freezes point at.
  static constexpr unsigned long USB_SLEEP_HOLDOFF_MS = 3000;
  unsigned long lastUsbSeenMs = 0;

  // USB-Serial-JTAG SOF activity, sampled by update(): the host sends a SOF
  // frame every 1 ms while the bus is enumerated, so a frame index that moved
  // between two samples means a live host link. Catches what the charge-based
  // X3 check misses: a data-only cable, and any cable once the battery is full
  // (charge current ~0). Samples must be >SOF_SAMPLE_MS apart — update() can be
  // called back-to-back (inner input loops), and adjacent reads would compare
  // equal and flicker the verdict.
  uint16_t lastSofFrameIndex = 0;
  unsigned long sofLastSampleMs = 0;
  bool usbSofActive = false;
  static constexpr unsigned long SOF_SAMPLE_MS = 10;

  // Per-device electrical/charge-inference USB check (fresh read; X3 = BQ27220
  // charge current over I2C, X4 = VBUS-driven level on GPIO20).
  bool isUsbElectricalConnected() const;

  // Shared body of update()/pollUsbState(): SOF sampling + throttled electrical
  // check + combined-verdict edge tracking.
  void updateUsbState(unsigned long now);

 public:
  enum class DeviceType : uint8_t { X4, X3 };

 private:
  DeviceType _deviceType = DeviceType::X4;

 public:
  HalGPIO() = default;

  // Inline device type helpers for cleaner downstream checks
  inline bool deviceIsX3() const { return _deviceType == DeviceType::X3; }
  inline bool deviceIsX4() const { return _deviceType == DeviceType::X4; }
  bool isXteinkDevice() const;

  // True when the board's page buttons sit on the left/right screen edges
  // (X3, X4 Pro) rather than an off-screen vertical rocker. Drives side-hint
  // placement and the flipped large-step direction in selection activities.
  // Keyed off the active BoardConfig profile, not the X3/X4 runtime detection.
  bool hasEdgeSideButtons() const;

  // Start button GPIO and setup SPI for screen and SD card
  void begin();

  // Button input methods
  void update();
  // A button contact is closed RIGHT NOW: a raw read, no debounce, no edge
  // state touched, so it can be asked from inside long work on the loop task
  // (the reader's background chapter build stops on it). X4/X3 only -- the ADC
  // ladder and the power pin; on the Picco a raw read would run the touch state
  // machine, so it answers false and a press is seen at the next update().
  bool isButtonContactClosed();
  bool isPressed(uint8_t buttonIndex) const;
  bool wasPressed(uint8_t buttonIndex) const;
  bool wasAnyPressed() const;
  bool wasReleased(uint8_t buttonIndex) const;
  bool wasAnyReleased() const;
  // True while a raw button-state change is still inside the debounce window.
  // The idle loop polls fast while this is set so the confirming sample lands
  // ~10 ms after the first; at the 50 ms light-sleep cadence a short tap can
  // otherwise appear in a single sample and never commit (dropped press).
  bool isDebouncePending() const;
  unsigned long getHeldTime() const;
  unsigned long getPowerButtonHeldTime() const;
  bool hasTouch() const;
  bool wasTouchTap(float& nx, float& ny) const;
  bool wasTouchDown(float& nx, float& ny) const;
  // Raw release edge, reported even when the contact was not a tap (swipe end,
  // drag-off). Snapshot builders forward it so interaction routing can clear
  // pressed state.
  bool wasTouchReleased() const;
  bool isTouchTapCandidate(float& nx, float& ny, unsigned long& heldMs) const;
  bool isTouchHeldAt(float& nx, float& ny) const;
  // One-shot long-press, fired by the SDK classifier while the finger is still
  // down (stationary contact held past its threshold). Position = touch-down
  // point. Callers that act on it should suppressTouchContact() so the lift
  // cannot also tap.
  bool wasTouchLongPress(float& nx, float& ny) const;
  // Drop the rest of the contact on the glass: no further tap, hold, release
  // or swipe from it. Self-clears once the contact ends. On the Picco a
  // keyboard calls this once a touch has typed a key, so the same contact
  // cannot also end as a Back swipe.
  void suppressTouchContact();
  unsigned long lastTouchHeldMs() const;
  bool wasSwipe(float& nxStart, float& nyStart, float& nxEnd, float& nyEnd) const;
  bool wasTouchActivity() const;
  void setSharedConfirmPowerShortPressEmitsPower(bool enabled);

#if FREEINK_DEVICE_PICCO
  // --- BOOX Picco (upstream 261726f61) -------------------------------------
  // Gated to the Picco env so the X4/X3/Sticky builds compile exactly what they
  // did; the SDK calls behind these are the Picco SDK port's.
  //
  // Two-position slide switch: debounced position.
  bool hasToggleSwitch() const;
  bool isToggleSwitchOn() const;
  // External (USB) power as the SGM41562 charger reports it, WITHOUT the SOF
  // host-link sample isUsbConnected() also folds in. That sample is only
  // refreshed by update(), which nothing calls while the sleep hold below is
  // light-sleeping, so a cable pulled from a computer would read as still
  // attached forever. This is upstream's isUsbConnected() for the Picco.
  bool isUsbPowerPresent() const;
  // Puts the TMA525C touch controller to sleep before deep sleep. Call after
  // the frontlight is off: both share the I2C bus.
  void prepareForDeepSleep();

  // Touch is for the on-screen keyboards and nothing else on this board (owner
  // 2026-11-05: "make a touch version just for the keyboard on pico"; the rest
  // of the fork stays buttons-only, docs/daisywheel.md). Every touch query
  // above (tap, touch-down, held point, held time, swipe, touch activity)
  // reads as "no touch" until a keyboard switches this on, so the Sticky-era
  // touch paths this fork inherited (the Home and menu swipes, tap rows,
  // swipe paging, reader tap zones, tap-to-dismiss, the touch that resets the
  // auto-sleep timer) stay inert everywhere else. wasSwipe() stays false even
  // inside a keyboard: there, only taps and holds on keys count. Gestures
  // reach activities only as synthesized buttons (owner 2026-11-06), through
  // readTouchContact() and injectButtonTap() below.
  // hasTouch() is NOT gated: it says the hardware has touch, and the theme
  // reads it for layout (UITheme.cpp:39-44), so gating it would move screens.
  // Switching either way drops a contact already on the glass, so the finger
  // that opened a keyboard (or long-pressed OK on the one before) cannot type
  // a key when it lifts.
  void setKeyboardTouch(bool on);
  bool isKeyboardTouchOn() const { return keyboardTouch; }

  // The contact on the glass, NOT gated by setKeyboardTouch, for
  // MappedInputManager's gesture decoder ALONE (components/PiccoInput.h).
  // Outside keyboards every single-finger gesture is a synthesized button,
  // and inside them the left-edge swipe is Back (owner 2026-11-06; the Picco
  // has no Back button). True while a finger is down. `live` is false once
  // suppressTouchContact() has ended the contact; only when it is true are
  // nx/ny written (panel-native 0..1, like the touch queries above).
  // reportMs is the millis() of the controller's latest contact report.
  bool readTouchContact(float& nx, float& ny, bool& live, unsigned long& reportMs) const;
  // A synthesized tap on physical button `index`: pressed (edge and level)
  // until the next update(), released (edge) on that frame, as one quick
  // press of a real button reads. isPressed/wasPressed/wasReleased, the
  // wasAny pair and getHeldTime fold it in, so the activity-swap swallow, the
  // per-button hold timer and main.cpp's auto-sleep timer treat a gesture as
  // the press it stands for (iOS's synthesized presses count as activity too).
  void injectButtonTap(uint8_t index);
  // True while a finger is on the glass, whatever the gate says. For the main
  // loop's idle poll ALONE (main.cpp touchContactDown): the touch INT wakes
  // only the slice a contact starts in, so a contact sampled once per 50 ms
  // slice after that would give the Back swipe few samples. Not a touch
  // event: it neither types nor resets the auto-sleep timer.
  bool isTouchContactDown() const;
  // millis() of the controller's latest contact report, 0 before the first
  // (InputManager::getTouchPoint().timestamp). For the same idle poll: it
  // keeps polling fast for a moment after the glass goes quiet.
  unsigned long lastTouchReportMs() const;
#endif

  // --- Host keyboard text entry -------------------------------------------
  //
  // No-ops here, and they stay no-ops: this board has seven buttons and no
  // keyboard, which is why text entry pecks characters out of an on-screen
  // grid. They exist so a text-entry activity can be written once and pick up
  // a real keyboard wherever one exists -- today that is the simulator (the
  // Mac's keyboard, an iPhone's software keyboard, a Bluetooth keyboard
  // paired to the phone), where both are implemented for real.
  //
  // setTextEntryActive() is an announcement, not a request: the activity says
  // a text field is open on enter and closed on exit. A host that owns a
  // keyboard needs it for two things -- raising its on-screen one, and taking
  // the keyboard back off the button map while a field is open, since there
  // the letters P/S/H would otherwise be Power/Sleep/Home.
  //
  // consumeTypedText() drains whatever the host has typed since the last
  // call. It is a byte stream, not a char stream: printable input is UTF-8
  // and the three editing keys ride along as the control bytes below, so a
  // consumer walks the chunk and splits it on those. util/TypedTextInput.h
  // does exactly that, and is what both text-entry activities call.
  //
  // TextEntryLines says whether the open field is one line or many. A host
  // needs it because it has ONE Return key and this board has two separate
  // inputs: Confirm is a GPIO button here, while a paired keyboard's Enter
  // arrives as '\n' through the HID path (notes/HidKeymap.h maps usage 0x28).
  // The host has to choose between them per field -- Select on a single-line
  // grid, a line break in a multi-line editor -- and only the activity knows
  // which it opened. Nothing on this board reads it; it is announced for the
  // same reason the flag itself is.
  //
  // SingleSecret is a single-line field holding a key or token
  // (InputType::Secret). A host keyboard then turns off autocapitalization
  // and autocorrect, which would otherwise change a typed key unseen behind
  // the mask (docs/keys-and-paste-2026-11-26.md, pass 3).
  enum class TextEntryLines : uint8_t { Single, Multi, SingleSecret };
  void setTextEntryActive(bool /*active*/, TextEntryLines /*lines*/ = TextEntryLines::Single) {}
  bool consumeTypedText(std::string& /*out*/) { return false; }

  // Is a HOST's own software keyboard covering the screen right now?
  //
  // Always false here, and not a stub awaiting an implementation: this board
  // has no host and no software keyboard. It exists so an activity can ask the
  // question in ONE form that compiles everywhere, rather than every caller
  // carrying an #if for the simulator -- the simulator's HalGPIO answers it for
  // real (crosspoint-simulator/src/HalGPIO.h), and on a phone it is what says
  // the iOS keyboard is up.
  //
  // The editors use it to drop their own on-screen keyboard panel and give the
  // rows to text while a host keyboard is doing that job (owner ruling
  // 2026-08-16). Because this returns false on device, that branch folds away
  // and an X3 always draws its panel, exactly as before.
  bool isHostKeyboardVisible() const { return false; }

  static constexpr char TYPED_BACKSPACE = '\b';
  static constexpr char TYPED_COMMIT = '\n';
  static constexpr char TYPED_CANCEL = '\x1b';

  // --- Read-aloud page channel --------------------------------------------
  //
  // No-ops here for the mirror-image reason the keyboard channel above is:
  // this board has no speaker, and every host running the simulator has one.
  // The EPUB reader asks readAloudCaptureWanted() when it renders a page for
  // display and, when true, publishes that page's text and per-word rects
  // (ReadAloudWordRect above) through publishReadAloudPage() — and publishes
  // nullptr on exit ("no page", consumers stop speech). Here wanted is
  // constant false, so the capture branch folds away to nothing. The
  // simulator implements both for real and speaks the pages; the full
  // contract lives in its src/ReadAloudChannel.h.
  bool readAloudCaptureWanted() const { return false; }
  void publishReadAloudPage(const char* /*utf8*/, size_t /*utf8Len*/, const ReadAloudWordRect* /*rects*/,
                            size_t /*rectCount*/) {}

  // --- Font-family step channel ---------------------------------------------
  //
  // A no-op here for the same host-capability reason the keyboard channel
  // above is: this board cannot be shaken meaningfully (no accelerometer), and
  // a phone running the simulator can. A host shake in zen mode injects one
  // step; the EPUB reader polls this in its input handling and cycles to the
  // next reading font family (cycleReaderFontFamily(+1)). Constant false, so
  // the poll folds away on device. The simulator implements it for real; the
  // contract lives in its src/FontFamilyStepChannel.h (consume-once, bursts
  // collapse to one step).
  // Signed since 2026-08-29: 0 none, +1 next family, -1 previous. It was a
  // bool until "previous font" became an assignable gesture action and the
  // channel needed a direction to carry. Constant 0 here, so the poll still
  // folds away on device.
  int consumeFontFamilyStep() { return 0; }

  // --- Action-menu channel ---------------------------------------------------
  //
  // A no-op here for the same host-capability reason the channels above are:
  // Manage Files' per-item action menu is reachable on this board by held
  // Confirm, and a touchscreen host has no equivalent trigger for it. A host
  // gesture -- a bindable action in the iOS gesture table -- injects one
  // request; FileManagerActivity polls this in its input handling and, when
  // true, calls openActionMenu() exactly as held Confirm does. Constant
  // false, so the poll folds away on device. The simulator implements it for
  // real; the contract lives in its src/OpenActionMenuChannel.h
  // (consume-once, no direction, bursts collapse to one open).
  bool consumeOpenActionMenu() { return false; }

  // The reader's FINAL text-block insets — top after the paint-time cap-ink
  // trim, then right, bottom, left — in FRAMEBUFFER pixels (logical px times
  // the active render scale). A no-op here for the same reason the read-aloud
  // channel above is: nothing on this board sits outside the panel, so nothing
  // here could consume where the ink starts. A host drawing furniture around
  // the panel (the iOS zen paper sheet) needs the real insets to place the
  // page, instead of the calibrated constants that drifted the moment the
  // margin or font dial moved (crosspoint-simulator/docs/zen-page-margins.md
  // §4). EpubReaderActivity publishes on every render; the simulator's HalGPIO
  // stores the four values for its harness to read.
  void publishReaderTextInsets(int /*topPx*/, int /*rightPx*/, int /*bottomPx*/, int /*leftPx*/) {}

  // WHETHER THE PAGE ON SCREEN IS TURNED: a wide-table page ([T-021]) whose
  // table is turned clockwise, read by turning the device counter-clockwise
  // (docs/ui-conventions.md says which direction is meant). A no-op here,
  // for the same host-capability reason as the insets channel above: this board
  // cannot turn its own presentation, so nothing on it could consume the fact.
  // A host that CAN -- the iOS app rotates itself into landscape and shows the
  // table upright while such a page is up, and snaps back to portrait on the
  // next upright page (crosspoint-simulator/docs/turned-page-landscape-plan-2026-10-04.md)
  // -- needs to know which pages those are. EpubReaderActivity publishes once
  // per displayed page, and false on every path that leaves the page: the end
  // of the book, a build error, the reader's exit.
  void publishTurnedPage(bool /*turned*/) {}

  // WHICH PAGE OF WHICH BOOK IS ON SCREEN, published once per DISPLAYED page.
  // A no-op here for the same host-capability reason as the two channels above:
  // this panel's paper is a constant, so nothing on this board could consume a
  // page identity. A host EMULATING paper needs it, because paper is not a
  // constant -- the simulator seeds its letterpress sheet and its paper defects
  // from a hash of exactly these three numbers, so a given page is the same
  // sheet forever, including across a relaunch
  // (crosspoint-simulator/docs/paper-defects.md).
  //
  // bookKey must be STABLE ACROSS BUILDS AND PLATFORMS -- use readerBookKey()
  // below, never std::hash, whose result is implementation-defined and differs
  // between libc++ and libstdc++ (Epub's cache key uses it, and that is fine
  // because a cache is local; a sheet identity is not).
  //
  // (spineIndex, pageInSpine) IS the ordinal. The EPUB reader paginates one
  // Section at a time and has no book-cumulative page number; the pair is exact
  // where pageCount is only a watermark. Readers with a book-wide page number
  // (TXT, XTC) publish spineIndex 0.
  void publishReaderPageIdentity(uint64_t /*bookKey*/, int32_t /*spineIndex*/, int32_t /*pageInSpine*/) {}

  // WHICH SYSTEM SCREEN IS ON GLASS -- Home, Settings, a picker, a file list.
  // Same host-capability split as publishReaderPageIdentity above, and inert
  // here for the same reason: the device has no generated paper to seed.
  //
  // Published from Activity::onEnter() for every activity that is NOT a reader,
  // so the simulator's sheet is per-screen rather than per-launch, and the
  // screen you came from is the leaf that shows through the one you are on. A
  // reader is skipped there and keeps publishing its page identity from its
  // render instead; see crosspoint-simulator/src/SheetIdentity.h.
  //
  // screenKey is the FNV-1a of the activity's name, which must be stable across
  // builds and platforms for the same reason bookKey above must be.
  void publishScreenIdentity(uint32_t /*screenKey*/) {}

  // WHAT THE READER JUST PUT ON GLASS, AND WHAT IT WAS SET TO WHEN IT DID.
  //
  // Firmware-facing half of the same host-capability split as the four channels
  // above: an inline no-op here, a real sink in the simulator. It exists for the
  // owner's reading-usage experiment -- which font, which size, which spacing
  // actually got the most reading done -- and the design, the schema and the
  // power estimate are in crosspoint-simulator/docs/reading-experiments.md.
  //
  // WHY IT IS NOT publishReaderPageIdentity WITH MORE FIELDS. That channel is
  // about PAPER: the simulator seeds a sheet from it, it is consumed on the
  // present path, and it is superseded rather than cleared. This one is about a
  // LEDGER, is consumed by a file append, and carries the settings the identity
  // channel has no business knowing. Two consumers, two lifetimes, two channels.
  //
  // COST. Everything in the struct is a field read except `words`/`chars`/
  // `lines`, which are one walk of the already-laid-out page's element list --
  // no measurement, no string building, no allocation. That is the same walk
  // captureReadAloudPage does, minus the expensive half. Measure it against the
  // 30-130 ms a page turn costs before believing it matters.
  //
  // The struct is MIRRORED in the simulator's own src/HalGPIO.h, which shadows
  // this header on a simulator build, and the shared guard macro keeps a
  // translation unit that sees both from redefining it -- exactly the
  // arrangement readerBookKey() above uses, for exactly the same reason. The
  // POD itself sits at namespace scope beside ReadAloudWordRect, which is where
  // the simulator's copy lives too (its src/ReadingChannel.h).
  //
  // Called from the render path's commitment point, exactly once per page the
  // reader actually shows -- never from a prewarm scan of the next one.
  void publishReadingPage(const ReadingPageSample& /*sample*/) {}

  // Verify power button was held long enough after wakeup.
  // Returns true if verification succeeded, false if device should return to sleep.
  // Should only be called when wakeup reason is PowerButton.
  bool verifyPowerButtonWakeup(uint16_t requiredDurationMs, bool shortPressAllowed);

  // Check if USB is connected
  bool isUsbConnected() const;

  // Sample USB state without a full input update. Called during setup() BEFORE
  // the first e-ink refresh: the boot paint happens before loop() ever runs
  // update(), so without this the light-sleep slice guards see the unsampled
  // default ("no USB") and sleeping through the boot refresh kills a live CDC
  // link (charge-based X3 detection also reads false whenever the battery is
  // full). Two calls >=SOF_SAMPLE_MS apart establish the SOF verdict; the
  // method itself waits out the floor if called too soon after the last sample.
  void pollUsbState();

  // USB state as sampled by the last update() call.
  // Prefer this in per-loop polling: isUsbConnected() performs a fresh I2C read on X3.
  bool isUsbConnectedCached() const { return lastUsbConnected; }

  // The light-sleep guard (HalPowerManager::lightSleep and the e-ink BUSY slice):
  // USB now, by either signal -- the power check OR the host's SOF heartbeat,
  // which is the only signal on an X3 whose battery is full -- or seen within
  // USB_SLEEP_HOLDOFF_MS. Owner ruling 2026-11-08 "Keep, guard USB".
  bool isUsbSleepGuardActive() const {
    return lastUsbConnected || (lastUsbSeenMs != 0 && millis() - lastUsbSeenMs < USB_SLEEP_HOLDOFF_MS);
  }

  // Returns true once per edge (plug or unplug) since the last update()
  bool wasUsbStateChanged() const;

  enum class WakeupReason { PowerButton, AfterFlash, AfterUSBPower, Other };

  WakeupReason getWakeupReason() const;

  // Button indices
  static constexpr uint8_t BTN_BACK = 0;
  static constexpr uint8_t BTN_CONFIRM = 1;
  static constexpr uint8_t BTN_LEFT = 2;
  static constexpr uint8_t BTN_RIGHT = 3;
  static constexpr uint8_t BTN_UP = 4;
  static constexpr uint8_t BTN_DOWN = 5;
  static constexpr uint8_t BTN_POWER = 6;
};

extern HalGPIO gpio;
