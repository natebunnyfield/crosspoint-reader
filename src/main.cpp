#include <Arduino.h>
#include <BatteryMonitor.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <I18n.h>
#include <Logging.h>
#include <SPI.h>
#include <WiFi.h>
// Upstream 7e1476442: lib/EpdFont/scripts/share_builtin_tables.py (a pre-script) writes a packed
// copy of every face in builtinFonts/all.h into the build directory and defines the macro. A device
// image without it would still run, on ~405 KB more flash, so a device build refuses instead of
// warning. The iOS build (simulator repo CMake) does not run the script and takes the unpacked
// headers, which is the same code path with EpdFontData::builtinGlyphs == nullptr.
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
#include <BuiltinFontsShared.generated.h>
#else
#ifndef SIMULATOR
#error "share_builtin_tables.py did not run: built-in fonts would ship unpacked (platformio.ini extra_scripts)"
#endif
#include <builtinFonts/all.h>
#endif

#include <cstring>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SystemFont.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/boot_sleep/SleepScreenPolicy.h"
#include "util/KeyStore.h"
#ifndef CROSSPOINT_NO_DEVICE_FLASH
#include "activities/settings/SdFirmwareUpdateActivity.h"
#endif
// The Picco builds with CROSSPOINT_NO_DEVICE_FLASH (one app slot, nothing to
// flash into) but still confirms a pending boot: see the call at the end of
// setup().
#if !defined(CROSSPOINT_NO_DEVICE_FLASH) || FREEINK_DEVICE_PICCO
#include "network/OtaCommit.h"
#endif
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"
#include "util/LowBatteryGuard.h"

#if FREEINK_DEVICE_PICCO
#include <HalFrontlight.h>
#include <esp_heap_caps.h>

#include "components/PiccoInput.h"
#include "network/FirmwareBoardTag.h"
#include "util/SlideSwitch.h"
#endif
#if FREEINK_CAP_USB_MSC
#include "SilentRestart.h"
#include "platform/UsbSerialJtagHandoff.h"
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts()
#if CROSSPOINT_RENDER_SCALE > 1
                                                             ,
                                  renderer.getHiResSdCardFonts()
#endif
);
static unsigned long allowSleepAt = 0;
// Inactivity clock for auto-sleep. File scope, not a loop()-local static, because
// the simulator's iOS build wakes from deep sleep with a longjmp back into the
// same process instead of relaunching it. A function-local static keeps its
// pre-sleep value across that jump while millis() keeps counting, so the first
// post-wake loop() sees a stale timestamp already past the timeout and sleeps
// again immediately — the device looks unwakeable. setup() resets this
// explicitly; on real hardware that is a no-op, since a chip reset would have
// re-initialized it anyway.
static unsigned long lastActivityTime = 0;
// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;
// Cleared each time the power button is seen up. File scope, not a loop()-local
// static, for lastActivityTime's reason: the simulator's in-process wake keeps
// statics, so setup() re-arms it.
static bool powerReleasedSinceWake = false;

// Fonts
//
// Libre Franklin is the only built-in reading family (owner ruling 2026-08-07;
// Noto Serif, Noto Sans and Ubuntu were removed outright). The reader cuts are
// distinct symbols from the system-font matrix's 12 pt below — 2-bit
// compressed with italics versus the chrome's plain 1-bit regular/bold — so
// regenerating one can never silently downgrade the other, which was a real
// trap when Noto shared its 12 pt cut between the two roles.
//
// 14 pt sits outside OMIT_FONTS because getReaderFontId()'s default answer
// must resolve in every build, same as Noto Serif 14 always did.
EpdFont lfReader14RegularFont(&librefranklin_reader_14_regular);
EpdFont lfReader14BoldFont(&librefranklin_reader_14_bold);
EpdFont lfReader14ItalicFont(&librefranklin_reader_14_italic);
EpdFont lfReader14BoldItalicFont(&librefranklin_reader_14_bolditalic);
EpdFontFamily librefranklinReader14FontFamily(&lfReader14RegularFont, &lfReader14BoldFont, &lfReader14ItalicFont,
                                              &lfReader14BoldItalicFont);

#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
// 14 pt's hi-res cuts live HERE, outside OMIT_FONTS, for exactly the reason the
// 1x ones do: it is the default reading size and every configuration has it.
#define CP_READER_HIRES14(t)                                                                              \
  EpdFont lfReader14HiRes##t##R(&librefranklin_reader_14_regular_##t##x);                                 \
  EpdFont lfReader14HiRes##t##B(&librefranklin_reader_14_bold_##t##x);                                    \
  EpdFont lfReader14HiRes##t##I(&librefranklin_reader_14_italic_##t##x);                                  \
  EpdFont lfReader14HiRes##t##BI(&librefranklin_reader_14_bolditalic_##t##x);                             \
  EpdFontFamily librefranklinReader14HiRes##t##FontFamily(&lfReader14HiRes##t##R, &lfReader14HiRes##t##B, \
                                                          &lfReader14HiRes##t##I, &lfReader14HiRes##t##BI)
#if CROSSPOINT_RENDER_SCALE >= 2
CP_READER_HIRES14(2);
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
CP_READER_HIRES14(3);
#endif
#undef CP_READER_HIRES14
#endif

// Editor-group monospace (owner ruling 2026-08-06). Built in rather than read
// from the card: the editor asks for one size in four styles, ~83 KB for both
// families, and a built-in face works on a blank card AND cannot appear in the
// reading picker — an SD install into /fonts would do both the opposite ways.
// All four styles are real: MarkdownSpans renders bold, italic and bold-italic.
//
// OUTSIDE OMIT_FONTS, for the same reason Libre Franklin 14 pt is: every
// editor row must resolve in EVERY build. They were inside it until 2026-08-09
// (the monos) and 2026-08-11 (the iA faces), and the only build that
// defines the macro is iOS (crosspoint-simulator/ios/CMakeLists.txt), so on the
// phone the whole Editor Font setting collapsed — builtinFontIdFor() handed
// back ids the renderer had no glyphs for, and resolve() fell through to
// UI_10 chrome. "Built in" has to mean built into the binary that ships.
//
// Flash cost: ~72 KB for iA Writer Quattro. The _2x companions are dead flash
// on device (RENDER_SCALE=1, stripped by --gc-sections); they are present only
// for the simulator / iOS builds that run at RENDER_SCALE=2.
//
// FOUR families were here and are gone by owner ruling, all on 2026-08-15:
// Space Mono, then iA Writer Duo, iA Writer Mono and IBM Plex Mono. Their
// generated headers are still in builtinFonts/ and their recipes are still in
// sd-fonts.yaml — only the wiring was removed, so nothing here references them
// and they cost no flash. See the note above FAMILIES in notes/EditorFonts.h.
EpdFont iawriterquattro12RegularFont(&iawriterquattro_12_regular);
EpdFont iawriterquattro12BoldFont(&iawriterquattro_12_bold);
EpdFont iawriterquattro12ItalicFont(&iawriterquattro_12_italic);
EpdFont iawriterquattro12BoldItalicFont(&iawriterquattro_12_bolditalic);
EpdFontFamily iawriterquattro12FontFamily(&iawriterquattro12RegularFont, &iawriterquattro12BoldFont,
                                          &iawriterquattro12ItalicFont, &iawriterquattro12BoldItalicFont);
// The 14 pt cut of the same family. Two sizes, not two families -- the Editor
// Font Size setting picks between them (owner ruling 2026-08-15).
EpdFont iawriterquattro14RegularFont(&iawriterquattro_14_regular);
EpdFont iawriterquattro14BoldFont(&iawriterquattro_14_bold);
EpdFont iawriterquattro14ItalicFont(&iawriterquattro_14_italic);
EpdFont iawriterquattro14BoldItalicFont(&iawriterquattro_14_bolditalic);
EpdFontFamily iawriterquattro14FontFamily(&iawriterquattro14RegularFont, &iawriterquattro14BoldFont,
                                          &iawriterquattro14ItalicFont, &iawriterquattro14BoldItalicFont);

// PragmataPro is COMMERCIAL, so unlike every other family above its glyph
// tables are NOT in this repo: builtinFonts/pragmatapro_*.h are gitignored and
// regenerated locally by convert-builtin-fonts.sh from lib/EpdFont/local_fonts/.
// __has_include is what lets both trees compile from one source — a clone
// without the licensed TTFs simply does not register the row, and
// editorfonts::resolve() already refuses to return an id the renderer has no
// glyphs for, so it degrades to a built-in mono exactly like a card-only row.
// Deliberately NOT added to builtinFonts/all.h: that header is committed and
// unconditional, so a missing include there would break the build for everyone.
// Gate on the LARGEST size this block includes, not the smallest. Gating on 12
// asserted that a tree holding the 12 pt headers holds the 14 pt ones too --
// true only of a tree regenerated since 14 was added, which the primary
// checkout was not. It broke `pio run -e simulator` on a missing
// pragmatapro_14_bold.h while a clone with no licensed TTFs at all built fine,
// so the machines that HAVE the fonts were the only ones that failed. Gating on
// the strictest requirement cannot do that: a stale tree simply does not
// register the row and degrades down the already-handled no-TTF path. Re-run
// lib/EpdFont/scripts/convert-builtin-fonts.sh to get the face back.
#if __has_include(<builtinFonts/pragmatapro_14_regular.h>)
#define CROSSPOINT_HAS_PRAGMATAPRO 1
#include <builtinFonts/pragmatapro_12_bold.h>
#include <builtinFonts/pragmatapro_12_bolditalic.h>
#include <builtinFonts/pragmatapro_12_italic.h>
#include <builtinFonts/pragmatapro_12_regular.h>
#include <builtinFonts/pragmatapro_14_bold.h>
#include <builtinFonts/pragmatapro_14_bolditalic.h>
#include <builtinFonts/pragmatapro_14_italic.h>
#include <builtinFonts/pragmatapro_14_regular.h>
EpdFont pragmatapro12RegularFont(&pragmatapro_12_regular);
EpdFont pragmatapro12BoldFont(&pragmatapro_12_bold);
EpdFont pragmatapro12ItalicFont(&pragmatapro_12_italic);
EpdFont pragmatapro12BoldItalicFont(&pragmatapro_12_bolditalic);
// One guard covers both cuts, tested against the 14 pt header above so a tree
// carrying only the older 12 pt generation fails the test rather than the
// compile.
EpdFont pragmatapro14RegularFont(&pragmatapro_14_regular);
EpdFont pragmatapro14BoldFont(&pragmatapro_14_bold);
EpdFont pragmatapro14ItalicFont(&pragmatapro_14_italic);
EpdFont pragmatapro14BoldItalicFont(&pragmatapro_14_bolditalic);
EpdFontFamily pragmatapro14FontFamily(&pragmatapro14RegularFont, &pragmatapro14BoldFont, &pragmatapro14ItalicFont,
                                      &pragmatapro14BoldItalicFont);
EpdFontFamily pragmatapro12FontFamily(&pragmatapro12RegularFont, &pragmatapro12BoldFont, &pragmatapro12ItalicFont,
                                      &pragmatapro12BoldItalicFont);
#endif

// NittiTypewriter: same commercial/gitignored pattern as PragmataPro. Only the
// Regular TTF exists; Bold/Italic/BoldItalic are synthesised at build time by
// convert-builtin-fonts.sh using fontconvert.py's --synth-embolden-em 0.045
// --synth-slant-deg 11. The macro carries "NITTITYPEWRITER" so the 2x block
// below can reuse it without repeating the __has_include test.
// Gated on the largest size, for the reason spelled out at PragmataPro above.
#if __has_include(<builtinFonts/nittitypewriter_14_regular.h>)
#define CROSSPOINT_HAS_NITTITYPEWRITER 1
#include <builtinFonts/nittitypewriter_12_bold.h>
#include <builtinFonts/nittitypewriter_12_bolditalic.h>
#include <builtinFonts/nittitypewriter_12_italic.h>
#include <builtinFonts/nittitypewriter_12_regular.h>
#include <builtinFonts/nittitypewriter_14_bold.h>
#include <builtinFonts/nittitypewriter_14_bolditalic.h>
#include <builtinFonts/nittitypewriter_14_italic.h>
#include <builtinFonts/nittitypewriter_14_regular.h>
EpdFont nittitypewriter12RegularFont(&nittitypewriter_12_regular);
EpdFont nittitypewriter12BoldFont(&nittitypewriter_12_bold);
EpdFont nittitypewriter12ItalicFont(&nittitypewriter_12_italic);
EpdFont nittitypewriter12BoldItalicFont(&nittitypewriter_12_bolditalic);
// One guard, both cuts -- see the PragmataPro note above.
EpdFont nittitypewriter14RegularFont(&nittitypewriter_14_regular);
EpdFont nittitypewriter14BoldFont(&nittitypewriter_14_bold);
EpdFont nittitypewriter14ItalicFont(&nittitypewriter_14_italic);
EpdFont nittitypewriter14BoldItalicFont(&nittitypewriter_14_bolditalic);
EpdFontFamily nittitypewriter14FontFamily(&nittitypewriter14RegularFont, &nittitypewriter14BoldFont,
                                          &nittitypewriter14ItalicFont, &nittitypewriter14BoldItalicFont);
EpdFontFamily nittitypewriter12FontFamily(&nittitypewriter12RegularFont, &nittitypewriter12BoldFont,
                                          &nittitypewriter12ItalicFont, &nittitypewriter12BoldItalicFont);
#endif

#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
// Hi-res companions for the editor fonts, at whatever tier this build runs.
//
// The suffix is PASTED from CROSSPOINT_RENDER_SCALE rather than written out, so
// _2x and _3x are the same code and a new tier needs no edit here -- only a
// matching entry in convert-builtin-fonts.sh's HIRES_SCALES and a block in
// builtinFonts/all.h. Before this, every one of these declarations named _2x
// literally, which is why the scale was effectively frozen at two.
//
// CP_CAT has to be two levels deep: the argument must expand BEFORE the ##, or
// the paste would produce the literal `base_CROSSPOINT_RENDER_SCALEx`. The
// pieces are joined left to right so every intermediate is a valid identifier
// (`base_`, then `base_3`, then `base_3x`); pasting `3` onto `x` first would
// form `3x`, which is not one.
#define CP_CAT_(a, b) a##b
#define CP_CAT(a, b) CP_CAT_(a, b)
// `base` at tier `t`, e.g. CP_HR(librefranklin_8_bold, 3) -> librefranklin_8_bold_3x.
//
// The tier is now a PARAMETER rather than CROSSPOINT_RENDER_SCALE itself. The
// macro is instantiated once per tier from 2 up to the ceiling, because the
// factor actually rendered at is latched at startup and can be any of them --
// see RenderScale.h. Symbols get the tier in their name (`...HiRes3Font`) so
// the two sets coexist.
#define CP_HR(base, t) CP_CAT(CP_CAT(CP_CAT(base, _), t), x)

// One family's four hi-res faces at one tier. `sym` is the 1x symbol prefix, so
// the family keeps the name the registration code below already uses, with the
// tier appended.
#define CP_HIRES_FAMILY(sym, t, r, b, i, bi)                                                     \
  EpdFont sym##HiRes##t##RegularFont(&CP_HR(r, t));                                              \
  EpdFont sym##HiRes##t##BoldFont(&CP_HR(b, t));                                                 \
  EpdFont sym##HiRes##t##ItalicFont(&CP_HR(i, t));                                               \
  EpdFont sym##HiRes##t##BoldItalicFont(&CP_HR(bi, t));                                          \
  EpdFontFamily sym##HiRes##t##FontFamily(&sym##HiRes##t##RegularFont, &sym##HiRes##t##BoldFont, \
                                          &sym##HiRes##t##ItalicFont, &sym##HiRes##t##BoldItalicFont)

// Every hi-res family the build carries, at one tier. Instantiated per tier
// below; the commercial faces stay behind the same __has_include gates as their
// 1x cuts so a clone without the licensed sources still builds.
#define CP_HIRES_ALL_FAMILIES(t)                                                             \
  CP_HIRES_FAMILY(iawriterquattro12, t, iawriterquattro_12_regular, iawriterquattro_12_bold, \
                  iawriterquattro_12_italic, iawriterquattro_12_bolditalic);                 \
  CP_HIRES_FAMILY(iawriterquattro14, t, iawriterquattro_14_regular, iawriterquattro_14_bold, \
                  iawriterquattro_14_italic, iawriterquattro_14_bolditalic)

// ---- Tier 2 ----
#if CROSSPOINT_RENDER_SCALE >= 2
CP_HIRES_ALL_FAMILIES(2);
#ifdef CROSSPOINT_HAS_PRAGMATAPRO
// Same __has_include gate as the 1x cuts above, restated so the two blocks
// cannot drift. Without this the editor would blit pixel-doubled 1x PragmataPro
// next to crisp hi-res chrome -- the mixed-resolution bug drawTextRotated90CW
// shipped on 2026-08-04.
//
// The includes are spelled out per tier because a #include path cannot be
// token-pasted: '/' and '.' are not valid paste operands. Only the declarations
// go through CP_HIRES_FAMILY.
#include <builtinFonts/pragmatapro_12_bold_2x.h>
#include <builtinFonts/pragmatapro_12_bolditalic_2x.h>
#include <builtinFonts/pragmatapro_12_italic_2x.h>
#include <builtinFonts/pragmatapro_12_regular_2x.h>
#include <builtinFonts/pragmatapro_14_bold_2x.h>
#include <builtinFonts/pragmatapro_14_bolditalic_2x.h>
#include <builtinFonts/pragmatapro_14_italic_2x.h>
#include <builtinFonts/pragmatapro_14_regular_2x.h>
CP_HIRES_FAMILY(pragmatapro12, 2, pragmatapro_12_regular, pragmatapro_12_bold, pragmatapro_12_italic,
                pragmatapro_12_bolditalic);
CP_HIRES_FAMILY(pragmatapro14, 2, pragmatapro_14_regular, pragmatapro_14_bold, pragmatapro_14_italic,
                pragmatapro_14_bolditalic);
#endif
#ifdef CROSSPOINT_HAS_NITTITYPEWRITER
#include <builtinFonts/nittitypewriter_12_bold_2x.h>
#include <builtinFonts/nittitypewriter_12_bolditalic_2x.h>
#include <builtinFonts/nittitypewriter_12_italic_2x.h>
#include <builtinFonts/nittitypewriter_12_regular_2x.h>
#include <builtinFonts/nittitypewriter_14_bold_2x.h>
#include <builtinFonts/nittitypewriter_14_bolditalic_2x.h>
#include <builtinFonts/nittitypewriter_14_italic_2x.h>
#include <builtinFonts/nittitypewriter_14_regular_2x.h>
CP_HIRES_FAMILY(nittitypewriter12, 2, nittitypewriter_12_regular, nittitypewriter_12_bold, nittitypewriter_12_italic,
                nittitypewriter_12_bolditalic);
CP_HIRES_FAMILY(nittitypewriter14, 2, nittitypewriter_14_regular, nittitypewriter_14_bold, nittitypewriter_14_italic,
                nittitypewriter_14_bolditalic);
#endif
#endif  // ceiling >= 2

// ---- Tier 3 ----
#if CROSSPOINT_RENDER_SCALE >= 3
CP_HIRES_ALL_FAMILIES(3);
#ifdef CROSSPOINT_HAS_PRAGMATAPRO
#include <builtinFonts/pragmatapro_12_bold_3x.h>
#include <builtinFonts/pragmatapro_12_bolditalic_3x.h>
#include <builtinFonts/pragmatapro_12_italic_3x.h>
#include <builtinFonts/pragmatapro_12_regular_3x.h>
#include <builtinFonts/pragmatapro_14_bold_3x.h>
#include <builtinFonts/pragmatapro_14_bolditalic_3x.h>
#include <builtinFonts/pragmatapro_14_italic_3x.h>
#include <builtinFonts/pragmatapro_14_regular_3x.h>
CP_HIRES_FAMILY(pragmatapro12, 3, pragmatapro_12_regular, pragmatapro_12_bold, pragmatapro_12_italic,
                pragmatapro_12_bolditalic);
CP_HIRES_FAMILY(pragmatapro14, 3, pragmatapro_14_regular, pragmatapro_14_bold, pragmatapro_14_italic,
                pragmatapro_14_bolditalic);
#endif
#ifdef CROSSPOINT_HAS_NITTITYPEWRITER
#include <builtinFonts/nittitypewriter_12_bold_3x.h>
#include <builtinFonts/nittitypewriter_12_bolditalic_3x.h>
#include <builtinFonts/nittitypewriter_12_italic_3x.h>
#include <builtinFonts/nittitypewriter_12_regular_3x.h>
#include <builtinFonts/nittitypewriter_14_bold_3x.h>
#include <builtinFonts/nittitypewriter_14_bolditalic_3x.h>
#include <builtinFonts/nittitypewriter_14_italic_3x.h>
#include <builtinFonts/nittitypewriter_14_regular_3x.h>
CP_HIRES_FAMILY(nittitypewriter12, 3, nittitypewriter_12_regular, nittitypewriter_12_bold, nittitypewriter_12_italic,
                nittitypewriter_12_bolditalic);
CP_HIRES_FAMILY(nittitypewriter14, 3, nittitypewriter_14_regular, nittitypewriter_14_bold, nittitypewriter_14_italic,
                nittitypewriter_14_bolditalic);
#endif
#endif  // ceiling >= 3

#undef CP_HIRES_ALL_FAMILIES
#undef CP_HIRES_FAMILY
#endif

#ifndef OMIT_FONTS
// XXS (8 pt) and XS (10 pt), added 2026-08-26 with the two new reader slots.
// The built-in ramp is {8,10,12,14,16,18} and keeps its own 2 pt step; it does
// NOT match the SD families' point sizes, so the same slot reads one step
// larger here than on an installed family. Measured in src/ReaderFontSizes.h.
EpdFont lfReader8RegularFont(&librefranklin_reader_8_regular);
EpdFont lfReader8BoldFont(&librefranklin_reader_8_bold);
EpdFont lfReader8ItalicFont(&librefranklin_reader_8_italic);
EpdFont lfReader8BoldItalicFont(&librefranklin_reader_8_bolditalic);
EpdFontFamily librefranklinReader8FontFamily(&lfReader8RegularFont, &lfReader8BoldFont, &lfReader8ItalicFont,
                                             &lfReader8BoldItalicFont);
EpdFont lfReader10RegularFont(&librefranklin_reader_10_regular);
EpdFont lfReader10BoldFont(&librefranklin_reader_10_bold);
EpdFont lfReader10ItalicFont(&librefranklin_reader_10_italic);
EpdFont lfReader10BoldItalicFont(&librefranklin_reader_10_bolditalic);
EpdFontFamily librefranklinReader10FontFamily(&lfReader10RegularFont, &lfReader10BoldFont, &lfReader10ItalicFont,
                                              &lfReader10BoldItalicFont);
EpdFont lfReader12RegularFont(&librefranklin_reader_12_regular);
EpdFont lfReader12BoldFont(&librefranklin_reader_12_bold);
EpdFont lfReader12ItalicFont(&librefranklin_reader_12_italic);
EpdFont lfReader12BoldItalicFont(&librefranklin_reader_12_bolditalic);
EpdFontFamily librefranklinReader12FontFamily(&lfReader12RegularFont, &lfReader12BoldFont, &lfReader12ItalicFont,
                                              &lfReader12BoldItalicFont);

#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
// Hi-res reading cuts. Named for the 1x face each stands in for; carried for
// every tier the build can latch, exactly as the UI and editor families are.
#define CP_READER_HIRES(sz, t)                                                                                        \
  EpdFont lfReader##sz##HiRes##t##R(&librefranklin_reader_##sz##_regular_##t##x);                                     \
  EpdFont lfReader##sz##HiRes##t##B(&librefranklin_reader_##sz##_bold_##t##x);                                        \
  EpdFont lfReader##sz##HiRes##t##I(&librefranklin_reader_##sz##_italic_##t##x);                                      \
  EpdFont lfReader##sz##HiRes##t##BI(&librefranklin_reader_##sz##_bolditalic_##t##x);                                 \
  EpdFontFamily librefranklinReader##sz##HiRes##t##FontFamily(&lfReader##sz##HiRes##t##R, &lfReader##sz##HiRes##t##B, \
                                                              &lfReader##sz##HiRes##t##I, &lfReader##sz##HiRes##t##BI)
// 8/10/12/16/18: 14 pt is declared OUTSIDE this block, beside its own 1x twin,
// because OMIT_FONTS strips the other five and 14 is the default reading size
// every build must have. Getting this wrong is a link error naming a family
// that exists in one configuration and not the other.
#if CROSSPOINT_RENDER_SCALE >= 2
CP_READER_HIRES(8, 2);
CP_READER_HIRES(10, 2);
CP_READER_HIRES(12, 2);
CP_READER_HIRES(16, 2);
CP_READER_HIRES(18, 2);
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
CP_READER_HIRES(8, 3);
CP_READER_HIRES(10, 3);
CP_READER_HIRES(12, 3);
CP_READER_HIRES(16, 3);
CP_READER_HIRES(18, 3);
#endif
#endif

EpdFont lfReader16RegularFont(&librefranklin_reader_16_regular);
EpdFont lfReader16BoldFont(&librefranklin_reader_16_bold);
EpdFont lfReader16ItalicFont(&librefranklin_reader_16_italic);
EpdFont lfReader16BoldItalicFont(&librefranklin_reader_16_bolditalic);
EpdFontFamily librefranklinReader16FontFamily(&lfReader16RegularFont, &lfReader16BoldFont, &lfReader16ItalicFont,
                                              &lfReader16BoldItalicFont);
EpdFont lfReader18RegularFont(&librefranklin_reader_18_regular);
EpdFont lfReader18BoldFont(&librefranklin_reader_18_bold);
EpdFont lfReader18ItalicFont(&librefranklin_reader_18_italic);
EpdFont lfReader18BoldItalicFont(&librefranklin_reader_18_bolditalic);
EpdFontFamily librefranklinReader18FontFamily(&lfReader18RegularFont, &lfReader18BoldFont, &lfReader18ItalicFont,
                                              &lfReader18BoldItalicFont);

#endif  // OMIT_FONTS

// --- System font family -----------------------------------------------------
//
// The UI draws at three sizes -- a 3x2 matrix of 8/10/12 pt, regular and bold.
// Libre Franklin is the only chrome family (owner ruling 2026-08-07); the
// Ubuntu, Noto Sans and Noto Serif columns this matrix used to carry were
// removed with the rest of those families' font data.
//
// SMALL (8 pt) has a bold face now where it previously had only regular. That
// is additive -- nothing asked for bold at 8 pt before, and EpdFontFamily falls
// back to regular for a style it lacks, so the old single-face behavior is
// still what an 8pt bold request gets on any family that has no bold cut.
#define CP_UI_FAMILY(sym, r8, b8, r10, b10, r12, b12) \
  EpdFont sym##8R(&r8), sym##8B(&b8);                 \
  EpdFontFamily sym##8(&sym##8R, &sym##8B);           \
  EpdFont sym##10R(&r10), sym##10B(&b10);             \
  EpdFontFamily sym##10(&sym##10R, &sym##10B);        \
  EpdFont sym##12R(&r12), sym##12B(&b12);             \
  EpdFontFamily sym##12(&sym##12R, &sym##12B)

CP_UI_FAMILY(sysLibreFranklin, librefranklin_8_regular, librefranklin_8_bold, librefranklin_10_regular,
             librefranklin_10_bold, librefranklin_12_regular, librefranklin_12_bold);

// NOTO SANS, the coverage face behind the chrome (owner 2026-08-17, "put noto
// sans in as builtin"). NOT a second chrome family -- Libre Franklin is still
// the only face the UI draws with -- this is what drawText falls back to for a
// codepoint Libre Franklin has no glyph for. 2,965 codepoints against its 918.
//
// It carries NO ARROWS: measured, 0 of the 128 in U+2190-21FF. Whatever else
// this buys, it does not buy arrows in the chrome.
CP_UI_FAMILY(sysNotoSans, notosans_8_regular, notosans_8_bold, notosans_10_regular, notosans_10_bold,
             notosans_12_regular, notosans_12_bold);

// The same matrix at TIER times the ppem, for glyph blitting only. Named for
// the 1x face each stands in for, so `sysLibreFranklinHiRes3_8` is a 24 pt cut
// standing in for the 8 pt one. Suffix pasted by CP_HR, same as the editor
// families above, and instantiated once per tier for the same reason: the
// factor is latched at startup and the binary has to carry the companions for
// whichever tier the owner picked.
//
// LIBRE FRANKLIN ONLY, since 2026-08-22. The coverage face has no hi-res
// companions -- 4,325,323 bytes of binary for the codepoints Libre Franklin's
// own cut lacks (Greek, sub/superscripts, currency, fractions; it already
// carries Cyrillic and most of Latin Extended). Those now blit from the 1x
// table, per glyph, which is coarse rather than absent. Simulator repo,
// docs/ios-app-size.md A4.
#define CP_UI_HIRES(t)                                                                                         \
  CP_UI_FAMILY(sysLibreFranklinHiRes##t##_, CP_HR(librefranklin_8_regular, t), CP_HR(librefranklin_8_bold, t), \
               CP_HR(librefranklin_10_regular, t), CP_HR(librefranklin_10_bold, t),                            \
               CP_HR(librefranklin_12_regular, t), CP_HR(librefranklin_12_bold, t))
#if CROSSPOINT_RENDER_SCALE >= 2
CP_UI_HIRES(2);
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
CP_UI_HIRES(3);
#endif
#undef CP_UI_HIRES
#undef CP_UI_FAMILY

// Bind every UI slot to Libre Franklin. Called once at boot. SETTINGS.systemFont
// is deliberately not consulted: the SYSTEM_FONT values naming other families
// are retired -- their font data no longer exists -- and
// normalizeRetiredSettings() pins the stored byte back to SYSTEM_FONT_LIBREFRANKLIN
// on every load anyway.
void applySystemFont(GfxRenderer& renderer) {
  // replaceFont, not insertFont: setupDisplayAndFonts can run more than once
  // (simulator wake path), and insertFont refuses to overwrite an id it holds.
  renderer.replaceFont(SMALL_FONT_ID, sysLibreFranklin8);
  renderer.replaceFont(UI_10_FONT_ID, sysLibreFranklin10);
  renderer.replaceFont(UI_12_FONT_ID, sysLibreFranklin12);

  // The coverage face, then the mapping that makes it one. setFallbackFont is
  // the same hook the SD-card CJK path uses (SdCardFontSystem.cpp), so this
  // rides machinery that already exists rather than adding a second notion of
  // "what to draw when the glyph is missing".
  renderer.replaceFont(NOTOSANS_UI_8_FONT_ID, sysNotoSans8);
  renderer.replaceFont(NOTOSANS_UI_10_FONT_ID, sysNotoSans10);
  renderer.replaceFont(NOTOSANS_UI_12_FONT_ID, sysNotoSans12);
  renderer.setFallbackFont(SMALL_FONT_ID, NOTOSANS_UI_8_FONT_ID);
  renderer.setFallbackFont(UI_10_FONT_ID, NOTOSANS_UI_10_FONT_ID);
  renderer.setFallbackFont(UI_12_FONT_ID, NOTOSANS_UI_12_FONT_ID);

#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
  // Whichever tier this process latched at startup, and NONE at scale 1 --
  // there the 1x face already is the framebuffer's density, and registering a
  // companion would blit glyphs three times too big. Falling through the switch
  // is therefore the correct scale-1 behaviour, not an oversight.
  switch (cp::renderScale()) {
#if CROSSPOINT_RENDER_SCALE >= 2
    case 2:
      renderer.registerHiResBuiltinFont(SMALL_FONT_ID, sysLibreFranklinHiRes2_8);
      renderer.registerHiResBuiltinFont(UI_10_FONT_ID, sysLibreFranklinHiRes2_10);
      renderer.registerHiResBuiltinFont(UI_12_FONT_ID, sysLibreFranklinHiRes2_12);
      // The coverage face gets NONE, deliberately (2026-08-22): drawText's
      // hi-res branch is per glyph and simply falls through to the 1x table
      // when there is no companion, so a Greek or fraction glyph coarsens
      // where it used to be supersampled. It does not vanish and it does not
      // change size -- renderCharImpl reads the density off the EpdFontData it
      // is handed, and the 1x branch is handed the 1x face.
      break;
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
    case 3:
      renderer.registerHiResBuiltinFont(SMALL_FONT_ID, sysLibreFranklinHiRes3_8);
      renderer.registerHiResBuiltinFont(UI_10_FONT_ID, sysLibreFranklinHiRes3_10);
      renderer.registerHiResBuiltinFont(UI_12_FONT_ID, sysLibreFranklinHiRes3_12);
      break;
#endif
    default:
      break;
  }
#endif
}

// measurement of power button press duration calibration value
unsigned long t1 = 0;
unsigned long t2 = 0;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. On hardware startDeepSleep()
// does not return, so the latch ends at the wakeup reset; setup() clears it
// explicitly for the simulator's in-process wake, where it would otherwise stay
// latched and silently disable silentRestart() for the rest of the session.
static bool deepSleepInProgress = false;

// File scope so setup() can reset it: the simulator's in-process wake keeps
// statics, and a guard still armed and "empty since" before the sleep would
// put the device straight back to sleep on the first sample.
static LowBatteryGuard lowBatteryGuard;

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it (upstream 3f874f847). SETTINGS.frontlightOn is the saved
// preference and legitimately diverges from the live state (a wake with Restore
// Light on Wake off leaves the light off while the saved "was on" is kept), so
// the live state rides across the reboot instead. Cleared with the magic in
// setup(). Only the Picco has a frontlight.
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
#if FREEINK_DEVICE_PICCO
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
#else
  silentRebootPayload = 0;
#endif
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

void silentRestart() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Silent restart (target=home)");
  // E-ink retains the previous frame until Home's first paint lands (~2-3s).
  // Without an overlay, users don't see the reboot and fire input through to
  // Home. Select on the default selectorIndex=0 then opens the most-recent
  // book, looking like a trampoline back to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToReader() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_READER);
  LOG_DBG("MAIN", "Silent restart (target=reader)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

#if FREEINK_CAP_USB_MSC
void restartToHomeAfterStorageHandoff() {
  // Never reached while sleeping in practice: USB Drive's exclusive loop (see
  // loop()) skips every sleep path. Kept from upstream as the same guard
  // silentRestart() carries.
  if (deepSleepInProgress) return;
  // Home, not the reader: the host may have moved, renamed or deleted the
  // open book, so there is nothing safe to resume.
  silentRebootTarget = SILENT_REBOOT_TARGET_HOME;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}
#endif

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

// The frame file persists across the wake and is rewritten IN PLACE at the
// next quick-resume sleep (O_RDWR, no truncate), so the only thing the card
// sees per cycle is data sectors into clusters the file already owns -- no FAT
// or directory write at all (SdFat dirties the entry only on growth, and no
// date-time callback is registered). Creating it on every sleep and removing it
// on every wake was two FAT-touching operations per cycle, each a window in
// which a reset leaves an entry on freed clusters
// (docs/sd-card-corruption-2026-10-04.md).
//
// A persistent file needs its own freshness marker: a reset partway through the
// in-place write would otherwise leave a correct-size file that is half this
// sleep's frame and half the last one's, and a save that failed before writing
// would leave the previous frame intact -- both of which the old create-on-sleep
// file could not do. So the frame is followed by a 4-byte trailer that is VALID
// only between a completed save and the next load: the save marks it STALE
// before touching the frame and VALID after the last byte; the load marks it
// STALE once it has consumed the frame. Three single-sector data writes, still
// no FAT. Anything other than VALID shows the splash, exactly as a missing file
// did. state.json's showBootScreen, written just before the save, is still what
// routes the boot here; the trailer only says whether this file may be shown.
constexpr uint32_t SLEEP_FRAME_VALID = 0x51524653;  // 'QRFS'
constexpr uint32_t SLEEP_FRAME_STALE = 0;

static bool writeSleepFrameTrailer(HalFile& file, const size_t frameSize, const uint32_t marker) {
  return file.seek(frameSize) && file.write(&marker, sizeof(marker)) == sizeof(marker);
}

static void saveSleepFrameBuffer() {
  const size_t size = renderer.getBufferSize();
  const size_t total = size + sizeof(uint32_t);
  HalFile file = Storage.open(SLEEP_FRAME_FILE, O_RDWR);
  if (!file || file.isDirectory() || file.fileSize() != total) {
    // First sleep, a size change, or something else at that path: (re)create.
    if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) {
      Storage.remove(SLEEP_FRAME_FILE);  // whatever is there must not be shown
      return;
    }
  }
  bool ok = true;
  if (file.fileSize() == total) {
    // Existing file: stale first, so a reset anywhere below leaves nothing
    // the next boot will show. (A fresh file cannot seek to the trailer yet; a
    // reset during its write leaves a short file, which the load rejects.)
    ok = writeSleepFrameTrailer(file, size, SLEEP_FRAME_STALE) && file.seek(0);
  }
  ok = ok && file.write(renderer.getFrameBuffer(), size) == size;
  ok = ok && writeSleepFrameTrailer(file, size, SLEEP_FRAME_VALID);
  ok = file.close() && ok;  // a failed close is a failed save
  if (!ok) {
    LOG_ERR("SLP", "Saving the sleep frame failed; removing it");
    Storage.remove(SLEEP_FRAME_FILE);
  }
}

static bool loadSleepFrameBuffer() {
  const size_t size = display.getBufferSize();
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  uint32_t marker = SLEEP_FRAME_STALE;
  const bool shaped = file.fileSize() == size + sizeof(marker) &&
                      file.read(display.getFrameBuffer(), size) == static_cast<int>(size) &&
                      file.read(&marker, sizeof(marker)) == static_cast<int>(sizeof(marker));
  file.close();
  if (!shaped) {
    Storage.remove(SLEEP_FRAME_FILE);  // wrong shape: not reusable in place either
    return false;
  }
  if (marker != SLEEP_FRAME_VALID) return false;  // an interrupted save; the file stays for reuse
  // Consumed. Stale now, so a reset before the next save's own marking cannot
  // bring this frame back a second time.
  HalFile rw = Storage.open(SLEEP_FRAME_FILE, O_RDWR);
  if (rw) {
    writeSleepFrameTrailer(rw, size, SLEEP_FRAME_STALE);
    rw.close();
  }
  return true;
}

#if FREEINK_DEVICE_PICCO
// BOOX Picco (upstream 261726f61, 8f4d035cb). Applies the slide switch's
// position to the bound function at boot, on each change, and when its binding
// changes; the physical position stays the source of truth, as on stock.
static void handleSlideSwitch() {
  static int appliedAction = -1;
  static int appliedOn = -1;
  if (!gpio.hasToggleSwitch()) return;
  // Compare the position, not the change edge: transfer loops poll input and
  // clear the edge before this runs.
  const bool on = gpio.isToggleSwitchOn();
  if (appliedAction == SETTINGS.slideSwitchAction && appliedOn == static_cast<int>(on)) return;
  appliedAction = SETTINGS.slideSwitchAction;
  appliedOn = on;
  switch (SETTINGS.slideSwitchAction) {
    case CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE:
      // This fork's night mode is Dark Mode, and it reaches the panel only
      // through setInverted(), exactly as the Settings row pushes it.
      if ((SETTINGS.darkMode != 0) == on) return;
      SETTINGS.darkMode = on ? 1 : 0;
      display.setInverted(on);
      break;
    default:
      // Also compare the saved state: setup() lit the light from the switch
      // without updating it.
      if (!Frontlight.present() || (Frontlight.isOn() == on && (SETTINGS.frontlightOn != 0) == on)) return;
      Frontlight.setOn(on);
      SETTINGS.frontlightOn = on ? 1 : 0;
      break;
  }
  SETTINGS.saveToFile();
  activityManager.requestUpdate();
  LOG_INF("SWITCH", "Slide switch %s", on ? "on" : "off");
}

// Charge strip along the bottom of the retained sleep screen.
static void drawSleepChargeStrip(const bool charging, const uint16_t percent) {
  RenderLock lock;
  const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
  const int y = renderer.getScreenHeight() - h;
  renderer.fillRect(0, y, renderer.getScreenWidth(), h, false);
  char text[48];
  snprintf(text, sizeof(text), "%s  %u%%", charging ? tr(STR_CHARGING) : tr(STR_CHARGED), percent);
  renderer.drawCenteredText(SMALL_FONT_ID, y + 6, text);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  // The USB hold light-sleeps in its own loop until the cable goes, so the
  // main loop's 2 s idle power-off never runs: power the panel down here, or
  // it would stay powered all night on a charger (adversarial review
  // 2026-11-27 of "Stay powered", finding 1).
  display.powerOffIdlePanel();
}

// Shows the charge strip while the power HAL holds sleep on USB power, and
// removes it again if USB goes away. Returns true when the power button ended
// the hold.
static bool holdSleepWhileUsbPowered() {
  if (!gpio.isUsbPowerPresent()) return false;
  // Keep the sleep frame so unplugging can remove the strip. 48 KB of PSRAM,
  // freed when the hold ends.
  const size_t frameSize = renderer.getBufferSize();
  auto* const sleepFrame = static_cast<uint8_t*>(heap_caps_malloc(frameSize, MALLOC_CAP_SPIRAM));
  if (sleepFrame) memcpy(sleepFrame, renderer.getFrameBuffer(), frameSize);
  const bool buttonPressed = powerManager.holdWhileUsbPowered(gpio, drawSleepChargeStrip);
  if (sleepFrame) {
    if (!buttonPressed) {
      RenderLock lock;
      memcpy(renderer.getFrameBuffer(), sleepFrame, frameSize);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    heap_caps_free(sleepFrame);
  }
  return buttonPressed;
}
#endif

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

#if FREEINK_DEVICE_PICCO
  // Light off first (upstream b824acb78): the sleep screen's render and the frame save below take a few seconds.
  // The I2C LED driver keeps its state through deep sleep; SETTINGS.frontlightOn keeps the preference for wake.
  Frontlight.setOn(false);
#endif

  // Must be the SAME decision SleepActivity::onEnter makes, hence the shared
  // policy: this one picks whether to save the frame buffer and skip the boot
  // screen, and if the two ever disagreed the device would either restore a
  // frame nothing drew or drop the one it did.
  const bool isQuickResumeSleep =
      sleepscreen::shouldQuickResume(SETTINGS.sleepScreen, SETTINGS.quickResumeSleepScreen, fromTimeout);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  activityManager.goToSleep(fromTimeout);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if FREEINK_DEVICE_PICCO
  // The light went off at the top. On USB power, hold in light sleep with the
  // charge strip until the cable goes or the power button is pressed. That needs
  // the panel awake, so it runs before display.deepSleep().
  {
    // The sleep screen's own refresh left the rails up ("Stay powered").
    RenderLock lock;
    display.powerOffIdlePanel();
  }
  const bool wakeOnHeldButton = holdSleepWhileUsbPowered();
#endif

  display.deepSleep();
#if FREEINK_DEVICE_PICCO
  Storage.prepareForDeepSleep();
#endif
  LOG_DBG("MAIN", "Entering deep sleep");

#if FREEINK_DEVICE_PICCO
  powerManager.startDeepSleep(gpio, wakeOnHeldButton);
#else
  powerManager.startDeepSleep(gpio);
#endif
}

void setupDisplayAndFonts(bool seamless = false) {
  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  // Reading faces carry their point size: line spacing is a percentage of it (upstream 072b6fc74).
  librefranklinReader14FontFamily.setPointSize(14);
  renderer.insertFont(LIBREFRANKLIN_READER_14_FONT_ID, librefranklinReader14FontFamily);
  // Registered unguarded, matching where the families are now defined. The
  // Editor Font picker's availability mark is literally
  // renderer.getFontMap().count(id), so a face defined but never inserted here
  // still reports "Not on card" — the definition and the insert have to leave
  // OMIT_FONTS together or the move buys nothing.
  renderer.insertFont(IAWRITERQUATTRO_12_FONT_ID, iawriterquattro12FontFamily);
  renderer.insertFont(IAWRITERQUATTRO_14_FONT_ID, iawriterquattro14FontFamily);
#ifdef CROSSPOINT_HAS_PRAGMATAPRO
  // Only when the local commercial cuts were built. When they were not, this
  // insert is absent, getFontMap().count() is 0, and the picker marks the row
  // unreachable rather than offering a face that would draw nothing.
  renderer.insertFont(PRAGMATAPRO_12_FONT_ID, pragmatapro12FontFamily);
  renderer.insertFont(PRAGMATAPRO_14_FONT_ID, pragmatapro14FontFamily);
#endif
#ifdef CROSSPOINT_HAS_NITTITYPEWRITER
  renderer.insertFont(NITTITYPEWRITER_12_FONT_ID, nittitypewriter12FontFamily);
  renderer.insertFont(NITTITYPEWRITER_14_FONT_ID, nittitypewriter14FontFamily);
#endif
#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
  // Hi-res companions for every editor font, at the tier this process latched.
  // drawText() checks getHiResFamily() for any font id, so without these the
  // editor activities (NoteEditorActivity, ClaudeChatActivity) render at 1x on
  // a supersampled build. At scale 1 none are registered -- see applySystemFont.
#define CP_REG_HIRES_EDITOR(t)                                                                          \
  renderer.registerHiResBuiltinFont(IAWRITERQUATTRO_12_FONT_ID, iawriterquattro12HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(IAWRITERQUATTRO_14_FONT_ID, iawriterquattro14HiRes##t##FontFamily); \
  CP_REG_HIRES_PRAGMATA(t)                                                                              \
  CP_REG_HIRES_NITTI(t)
#ifdef CROSSPOINT_HAS_PRAGMATAPRO
#define CP_REG_HIRES_PRAGMATA(t)                                                                \
  renderer.registerHiResBuiltinFont(PRAGMATAPRO_12_FONT_ID, pragmatapro12HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(PRAGMATAPRO_14_FONT_ID, pragmatapro14HiRes##t##FontFamily);
#else
#define CP_REG_HIRES_PRAGMATA(t)
#endif
#ifdef CROSSPOINT_HAS_NITTITYPEWRITER
#define CP_REG_HIRES_NITTI(t)                                                                           \
  renderer.registerHiResBuiltinFont(NITTITYPEWRITER_12_FONT_ID, nittitypewriter12HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(NITTITYPEWRITER_14_FONT_ID, nittitypewriter14HiRes##t##FontFamily);
#else
#define CP_REG_HIRES_NITTI(t)
#endif
  switch (cp::renderScale()) {
#if CROSSPOINT_RENDER_SCALE >= 2
    case 2:
      CP_REG_HIRES_EDITOR(2)
      break;
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
    case 3:
      CP_REG_HIRES_EDITOR(3)
      break;
#endif
    default:
      break;
  }
#undef CP_REG_HIRES_EDITOR
#undef CP_REG_HIRES_PRAGMATA
#undef CP_REG_HIRES_NITTI
#endif
#if defined(CROSSPOINT_RENDER_SCALE) && CROSSPOINT_RENDER_SCALE > 1
    // THE BUILT-IN READING FACE HAD NO COMPANIONS AT ALL until 2026-08-18, so a
    // book read in it was blitted at 1x on a supersampled build while every other
    // family here had its tiers. Nothing reported it: drawText falls back to the
    // 1x table silently when getHiResFamily() finds nothing.
#ifdef OMIT_FONTS
// Only 14 pt exists in this configuration; the other three sizes were stripped.
#define CP_REG_HIRES_READER(t) \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_14_FONT_ID, librefranklinReader14HiRes##t##FontFamily)
#else
#define CP_REG_HIRES_READER(t)                                                                                   \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_8_FONT_ID, librefranklinReader8HiRes##t##FontFamily);   \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_10_FONT_ID, librefranklinReader10HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_12_FONT_ID, librefranklinReader12HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_14_FONT_ID, librefranklinReader14HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_16_FONT_ID, librefranklinReader16HiRes##t##FontFamily); \
  renderer.registerHiResBuiltinFont(LIBREFRANKLIN_READER_18_FONT_ID, librefranklinReader18HiRes##t##FontFamily)
#endif
  switch (cp::renderScale()) {
#if CROSSPOINT_RENDER_SCALE >= 2
    case 2:
      CP_REG_HIRES_READER(2);
      break;
#endif
#if CROSSPOINT_RENDER_SCALE >= 3
    case 3:
      CP_REG_HIRES_READER(3);
      break;
#endif
    default:
      break;
  }
#undef CP_REG_HIRES_READER
  // Positive evidence, because the failure mode is SILENT: drawText falls back
  // to the 1x table when no companion is registered and says nothing, which is
  // how this face went without any for as long as it did.
  LOG_INF("FONT", "Built-in reader hi-res companions registered at %dx", (int)cp::renderScale());
#endif
#ifndef OMIT_FONTS
  librefranklinReader8FontFamily.setPointSize(8);
  librefranklinReader10FontFamily.setPointSize(10);
  librefranklinReader12FontFamily.setPointSize(12);
  librefranklinReader16FontFamily.setPointSize(16);
  librefranklinReader18FontFamily.setPointSize(18);
  renderer.insertFont(LIBREFRANKLIN_READER_8_FONT_ID, librefranklinReader8FontFamily);
  renderer.insertFont(LIBREFRANKLIN_READER_10_FONT_ID, librefranklinReader10FontFamily);
  renderer.insertFont(LIBREFRANKLIN_READER_12_FONT_ID, librefranklinReader12FontFamily);
  renderer.insertFont(LIBREFRANKLIN_READER_16_FONT_ID, librefranklinReader16FontFamily);
  renderer.insertFont(LIBREFRANKLIN_READER_18_FONT_ID, librefranklinReader18FontFamily);
#endif  // OMIT_FONTS
  // Fills SMALL / UI_10 / UI_12 from the chosen system font, and on a 2x build
  // registers the matching hi-res companions alongside them.
  applySystemFont(renderer);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);

  LOG_DBG("MAIN", "Fonts setup");
}

#ifndef SIMULATOR
// Pin the Arduino loopTask stack explicitly.
//
// Without this the size comes from whichever WEAK getArduinoLoopTaskStackSize()
// the linker happens to pick: the Arduino core's (CONFIG_ARDUINO_LOOP_STACK_SIZE,
// 8192) or FreeInkUI's (16384). Which one lands depends on whether that archive
// member gets extracted at all — i.e. on link order, not on intent. This macro
// emits a STRONG definition that beats both, so the budget is deterministic.
//
// 16K because the deepest measured loopTask frames are large and can nest:
// getSettingsList's builder, CrossPointWebServer::handleDownload and
// WebDAVHandler::handleCopy are all multi-KB (each is being reduced separately,
// but headroom here is what turns a stack-canary panic into a non-event).
// Costs 8KB of DRAM against ~200KB free at link time.
SET_LOOP_TASK_STACK_SIZE(16 * 1024);
#endif

void setup() {
  BoardConfig::holdPowerRails();

  t1 = millis();

#ifdef ENABLE_SERIAL_LOG
  // Earliest possible Serial setup. The 250 ms stall before begin() lets the
  // USB Serial/JTAG peripheral finish power-on and lets the host complete USB
  // enumeration before we touch the CDC state — otherwise cold boot races
  // and the host has to be physically replugged for logs to flow. Warm reboot
  // worked without the delay because USB was already enumerated.
  //
  // Not on a wake from deep sleep: ENABLE_SERIAL_LOG is in the release envs
  // too, so this was 250 ms in front of every wake-to-page for every user,
  // cable or not (docs/lag-reduction-plan-2026-11-07.md, F8). The cost moves
  // to the one case that needs it: a device woken from sleep WITH a cable
  // attached may need a replug before its logs flow. A cold boot, a flash and
  // a reset keep the delay.
#ifdef SIMULATOR
  delay(250);
#else
  if (esp_reset_reason() != ESP_RST_DEEPSLEEP) delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  HalSystem::begin();
  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_READER) ? silentRebootTarget : 0;
  [[maybe_unused]] const bool silentRebootLightOn =
      isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  gpio.begin();
  powerManager.begin();
  halClock.begin();

  // First of two USB samples (second below, before display bring-up): the SOF
  // verdict needs two samples a frame apart, and it must be settled before the
  // first refresh — the boot paint's light-sleep slices would otherwise kill a
  // live CDC link whenever the charge-based check reads false (full battery,
  // data-only cable). See HalGPIO::pollUsbState().
  gpio.pollUsbState();

  // Light-sleep through the render task's e-ink BUSY wait (0.3-2 s of pure pin
  // polling) in short slices, waking exactly on the BUSY pin's completion level
  // (falls back to plain polling when WiFi/USB blocks light sleep)
  display.setBusyWaitSliceHook(
      [](int8_t busyPin, uint8_t busyLevel) { return powerManager.onEinkBusyWaitSlice(busyPin, busyLevel); });

  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    gpio.pollUsbState();  // settle the USB verdict before the error paint (see above)
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  HalSystem::checkPanic();

  SETTINGS.loadFromFile();
  // An old /github-token.txt or /claude-key.txt is deleted unread: File
  // Transfer and WebDAV would serve it (owner 2026-11-26, "Delete at boot").
  keystore::removeLegacyCardFiles();
  APP_STATE.loadFromFile();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);

  const auto wakeupReason = gpio.getWakeupReason();

#if FREEINK_DEVICE_PICCO
  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; a slide switch bound to
  // the light decides it from its position instead (upstream 261726f61,
  // 8f4d035cb), and still wins. A silent heap-defrag reboot replays the live
  // state it carried (upstream 3f874f847), so the reboot does not change the
  // light.
  const bool restoreLightOn = slideSwitchOwnsLight() ? gpio.isToggleSwitchOn()
                              : isSilentReboot       ? silentRebootLightOn
                                               : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);
#ifdef SIMULATOR
  // The Picco app's CRT tube (SettingsList.h): the simulator's HalFrontlight
  // publishes it with the light, so the page wakes on the stored tube.
  Frontlight.setTube(SETTINGS.crtTube);
#endif
#endif

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      LOG_DBG("MAIN", "Verifying power button press duration");
      if (!gpio.verifyPowerButtonWakeup(SETTINGS.getPowerButtonDuration(),
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP)) {
#if FREEINK_DEVICE_PICCO
        // Plugging in USB pulses the Picco's wake line; power on, as stock does.
        if (gpio.isUsbPowerPresent()) break;
        Storage.prepareForDeepSleep();
#endif
        powerManager.startDeepSleep(gpio);
      }
      wakePowerReleasePending = true;
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_PICCO
      // The Picco stays up after a USB-powered cold boot so native USB stays
      // available, as upstream keeps it (and the X4 Pro and others) awake.
      break;
#else
      // If USB power caused a cold boot, go back to sleep
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Recovery firmware mode: hold left side button (BTN_UP) together with the power button at
  // boot to skip directly to the SD-card firmware update screen. Useful on devices where USB
  // flashing has been locked down (e.g. recent X3 firmware).
  bool recoveryFirmwareMode = false;
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // Refresh the cached button state a few times — isPressed() needs ~half a second to settle
    // after boot per the HalGPIO contract. Use a millis-based deadline so we always wait the full
    // settle window even if the loop body takes longer than expected on slow boots.
    //
    // The half second is the ADC ladder's (X4/X3): its levels need it to
    // settle. The Picco's buttons are plain GPIOs and read true at once, so
    // they wait 50 ms -- a few debounce samples -- instead of putting 500 ms in
    // front of every Power wake (docs/lag-reduction-plan-2026-11-07.md, F8).
#if FREEINK_DEVICE_PICCO
    constexpr unsigned long settleMs = 50;
#else
    constexpr unsigned long settleMs = 500;
#endif
    const unsigned long settleStart = millis();
    while (millis() - settleStart < settleMs) {
      gpio.update();
      delay(10);
    }
    if (gpio.isPressed(HalGPIO::BTN_UP)) {
      recoveryFirmwareMode = true;
      LOG_INF("MAIN", "Recovery firmware mode (UP + POWER held at boot)");
    }
  }

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const BootResume resume = isSilentReboot                             ? BootResume::Silent
                            : isSleepWake && !APP_STATE.showBootScreen ? BootResume::SplashlessWake
                                                                       : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  // Splashless wake with no retained frame: the panel still physically shows
  // the sleep image, so a Home landing must paint it away with a clean refresh.
  bool needsWakeRefresh = false;

  // Second USB sample (first one right after powerManager.begin()): settles the
  // SOF host-link verdict before the first refresh can slice-sleep.
  gpio.pollUsbState();

  setupDisplayAndFonts(resume != BootResume::Splash);

  // Restore the stored polarity BEFORE the first paint of any kind. The
  // framebuffer is always logical (1 = white) whichever mode is active, so the
  // retained quick-resume frame carries no polarity of its own — it renders in
  // whatever mode is live when it is re-displayed. Setting the flag here is what
  // makes a dark-mode reader wake straight back into a dark page instead of
  // flashing a full-brightness white one and correcting on the next refresh.
  //
  // Cost: setInverted() marks the inversion dirty, which promotes the first
  // refresh from FAST to HALF (~1.7s, FreeInkDisplay.cpp:573-575). Only on the
  // boot that turns it on — a light-mode device sets false over false, which the
  // SDK drops as a no-op.
#if FREEINK_DEVICE_PICCO
  // Apply a switch moved during sleep before the first paint, so the wake
  // screen does not draw in the old dark mode and then repaint. After
  // setupDisplayAndFonts(), unlike upstream, because the dark-mode binding
  // pushes polarity into the display driver, which must be up for that.
  handleSlideSwitch();
#endif
  display.setInverted(SETTINGS.darkMode != 0);

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        // begin() clears the controller RAM, so restore the saved frame as the
        // baseline for the first paint, WITHOUT refreshing the panel: the page
        // (or Home) is the first thing drawn after a wake. Upstream f7eedbae1,
        // owner 2026-11-27 "drop": the loading mark that used to go out here
        // cost a refresh of its own. On the X3 the first page is a FAST
        // differential against this baseline. On the SSD1677 (X4, Picco) the
        // first refresh after begin() is promoted to the driver's initial full
        // sequence (Ssd1677Driver::initController arms _needsInitialFull); that
        // promotion used to land on the mark and now lands on the first page,
        // which is what keeps it clean over a cover-image sleep frame
        // (adversarial review 2026-11-07, finding 3; the FAST first page itself
        // is docs/lag-reduction-plan-2026-11-07.md, F8/plan 2.6).
        renderer.cleanupGrayscaleWithFrameBuffer();
        allowFastInitialReaderRefresh = true;
      } else {
        needsWakeRefresh = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      break;
  }

  if (recoveryFirmwareMode) {
#ifndef CROSSPOINT_NO_DEVICE_FLASH
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
#else
    // Recovery firmware mode is not available on this platform; fall through to normal boot.
    activityManager.goHome();
#endif
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // The device IS the current book: boot into the last-open one whenever it is
    // known, else the first EPUB on the card. Home exists only as the escape
    // hatch for the two cases that need it — crash recovery
    // (readerActivityLoadCount) and holding BACK during boot — so a bad book
    // cannot brick the device.
    if (!mappedInputManager.isPressed(MappedInputManager::Button::Back) && APP_STATE.readerActivityLoadCount == 0) {
      std::string zenPath = APP_STATE.openEpubPath;
      if (zenPath.empty()) {
        HalFile books = Storage.open("/books");
        while (books) {
          HalFile entry = books.openNextFile();
          if (!entry) break;
          char nameBuf[192];
          entry.getName(nameBuf, sizeof(nameBuf));
          const bool isDir = entry.isDirectory();
          entry.close();
          if (isDir) continue;
          const size_t len = strlen(nameBuf);
          if (len > 5 && strcasecmp(nameBuf + len - 5, ".epub") == 0) {
            zenPath = std::string("/books/") + nameBuf;
            break;
          }
        }
      }
      if (!zenPath.empty()) {
        APP_STATE.readerActivityLoadCount++;
        APP_STATE.saveToFile();
        activityManager.goToReader(zenPath, allowFastInitialReaderRefresh);
      } else {
        activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
      }
    } else {
      activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
    }
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    // Wait for the first paint before dispatching input. A boot-time
    // confirm edge could otherwise open the most recent book before Home is visible.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  allowSleepAt = millis() + 2000;
  // Both of these are what a chip reset would give us for free on hardware, and
  // what the simulator's in-process (longjmp) wake does not.
  lastActivityTime = millis();
  deepSleepInProgress = false;
  powerReleasedSinceWake = false;
  lowBatteryGuard = LowBatteryGuard{};

  // A panic's serial output is lost when USB CDC drops with the crash, so
  // replay the persisted record on the next boot instead. This is how the BLE
  // watchdog reboots were diagnosed.
  if (HalSystem::isRebootFromPanic()) {
    LOG_INF("MAIN", "Previous boot panicked: %s", HalSystem::getPanicInfo(true).c_str());
  }

  LOG_INF("MEM", "Boot complete: free=%u total=%u maxalloc=%u", (unsigned)ESP.getFreeHeap(),
          (unsigned)ESP.getHeapSize(), (unsigned)ESP.getMaxAllocHeap());

  // LAST, on purpose. If this boot is the trial run of a freshly installed OTA
  // image, reaching this line is the proof it works: the panel is up, the SD
  // card mounted (setup() returns early above if it did not), settings and
  // recent books loaded, and an activity routed. Confirming here cancels the
  // bootloader's pending rollback and makes the update permanent.
  //
  // Every path that fails before this leaves the image PENDING_VERIFY, and the
  // next boot reverts to the previous firmware on its own. That is the whole
  // anti-brick guarantee, and it is why this call sits after everything rather
  // than at the top. See src/network/OtaCommit.h.
  //
  // Gated with the include above: a build that cannot flash a partition has no
  // OTA image to confirm, and on iOS the whole update screen is excluded.
  //
  // The Picco is the exception to that gate. It builds without device flashing
  // (one app slot), but its image is installed into the stock ota_0 slot by an
  // outside tool -- `pio run -e picco -t upload`, or the stock web flasher's
  // "OTA update" mode -- and if that tool leaves the slot PENDING_VERIFY under
  // a stock bootloader with rollback enabled, an unconfirmed boot would fall
  // back to the `safeboot` partition on the next reset. Confirming is a no-op
  // in every other state, so it costs nothing to keep.
#if !defined(CROSSPOINT_NO_DEVICE_FLASH) || FREEINK_DEVICE_PICCO
  ota_commit::confirmBootIfPending();
#endif

#if FREEINK_DEVICE_PICCO
  // Keep the board tag in the Picco image. With CROSSPOINT_NO_DEVICE_FLASH
  // nothing else reads board_tag::TAG, so --gc-sections dropped it and a Sticky
  // would accept a Picco bin from SD or WebDAV (its validator only refuses a tag
  // naming another board). A volatile load cannot be optimized away; this
  // toolchain ignores __attribute__((retain)).
  static_cast<void>(*static_cast<const volatile char*>(board_tag::TAG));
#endif
}

// delay() counts ticks, and the tick stops while onEinkBusyWaitSlice() light-sleeps
// the chip (millis() is RTC-corrected on wake; the tick is not). A delay(10) mid-refresh
// would stretch to ~210 ms and starve button sampling. millis() stays honest.
static void delayWallClock(const unsigned long ms) {
  const unsigned long deadline = millis() + ms;
  while (static_cast<long>(millis() - deadline) < 0) {
    vTaskDelay(1);
  }
}

// Picco: a finger on the glass keeps the idle loop at the 100 Hz delay-poll.
// Touch is not user activity there outside keyboards (HalGPIO::wasTouchActivity),
// so a left-edge Back swipe on Home or in the reader arrives in light-sleep idle.
// The touch INT wakes the slice the contact starts in (HalPowerManager::lightSleep),
// but polled at 50 ms after that the swipe's few samples can fall short of the
// left-edge and 60 px tests. Not activity: the sleep timer is untouched.
// A RECOGNIZED gesture is activity, though: it arrives as a synthesized press
// (HalGPIO::injectButtonTap), which the wasAnyPressed() check in loop() sees.
// The fast poll also runs for CONTACT_FAST_POLL_MS after the controller's last
// contact report, so the next tap of a run is sampled at 100 Hz from its first
// report rather than up to a slice late (review minor, 2026-11-06). The first
// tap after a long idle is the INT wake's: nothing has reported yet.
static bool touchContactDown() {
#if FREEINK_DEVICE_PICCO
  return piccoinput::pollFast(gpio.isTouchContactDown(), millis(), gpio.lastTouchReportMs());
#else
  return false;
#endif
}

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;
  static unsigned long lastHeapSample = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  // Through MappedInputManager, not gpio directly: beyond gpio.update() this
  // settles the post-swap swallow's per-frame state at the frame boundary
  // (input-edge audit 2026-08-21, finding 6).
  mappedInputManager.update();

#if FREEINK_CAP_USB_MSC
  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host (upstream 218dc6aaf). Run
    // only the activity: no slide-switch settings save (an SD write, just
    // below), no serial screenshot, no auto-sleep, power-button sleep or
    // low-battery sleep (each writes the sleep frame or settings to the card),
    // and no normal navigation while the filesystem is detached. The activity
    // leaves only by rebooting.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself
      // times out the raw-storage handoff rather than entering deep sleep
      // detached. LOW_POWER_FREQ is 80 MHz on the Picco (BOARD_HAS_PSRAM),
      // upstream's X4 Pro value, not the C3's 10 MHz; USB-OTG at that clock is
      // UNCONFIRMED here (docs/usb-drive-picco.md).
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }
#endif

#if FREEINK_DEVICE_PICCO
  // Saves settings to the SD card when the switch moves; cheap otherwise (two
  // compares against the debounced position).
  handleSlideSwitch();
#endif

  // X3: load the cell's design capacity into the BQ27220 (it falls back to TI's 3000 mAh whenever the
  // gauge loses power). One short step per pass until it returns false; every other board returns false
  // at once. Under the render lock, so a step never overlaps the themes' gauge reads.
#ifndef SIMULATOR  // the simulator has no fuel gauge, and its BatteryMonitor stub has no loadDesignCapacity()
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }
#endif

  renderer.setFadingFix(SETTINGS.fadingFix);

  // Sample the heap into RTC memory unconditionally -- NOT gated on Serial.
  //
  // The MEM line below only exists with a cable attached, which is the one
  // situation in which you do not need a crash report. The device's real
  // crashes are heap exhaustion in daily use, and the report never said what
  // the heap was doing. This costs a few RTC bytes and three queries, and it
  // cannot be pushed out of the 16-line log ring by a retry storm.
  if (millis() - lastHeapSample >= 5000) {
    HalSystem::recordHeapSample();
    lastHeapSample = millis();
  }

  // The ROM console does not depend on Arduino USB CDC's connection state, so a
  // Sticky (ROM printf transport) printed no MEM line at all (upstream 3f70f5dfc).
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    LOG_INF("MEM", "Free: %d bytes, Total: %d bytes, Min Free: %d bytes, MaxAlloc: %d bytes", ESP.getFreeHeap(),
            ESP.getHeapSize(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
#ifdef BOARD_HAS_PSRAM
    // Upstream b7bceb56c. ESP.getFreeHeap() and friends read MALLOC_CAP_INTERNAL,
    // so the line above is the internal heap; the Picco's 8 MB PSRAM gets its own.
    LOG_INF("MEM", "PSRAM: Free: %u bytes, Total: %u bytes, Min Free: %u bytes, MaxAlloc: %u bytes",
            static_cast<unsigned>(ESP.getFreePsram()), static_cast<unsigned>(ESP.getPsramSize()),
            static_cast<unsigned>(ESP.getMinFreePsram()), static_cast<unsigned>(ESP.getMaxAllocPsram()));
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      bool handled = true;
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
      } else {
        handled = false;
      }
      // Raw print, not LOG_*: debugging_monitor.py keys on this ack to report
      // command success, so it must survive LOG_LEVEL=0 builds. Commands
      // compiled out of this build report unknown.
      logSerial.printf(handled ? "CMDACK:%s\n" : "CMDERR:unknown:%s\n", cmd.c_str());
    }
  }

  // Check for any user activity (button press or release) or active background work
  if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || activityManager.preventAutoSleep()) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  // Let wake continue as soon as its hold has been verified. The release can
  // arrive after setup, so consume that one input frame rather than making it
  // a page turn, refresh, or other short power-button action.
  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    wakePowerReleasePending = false;
    return;
  }

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
#if FREEINK_DEVICE_PICCO
  // On USB power the Picco does not sleep on the idle timer: its sleep, even
  // with the cable in, light-sleeps the chip (holdSleepWhileUsbPowered), and
  // a sleeping Picco answers no USB-Serial/JTAG reset, so it could not be
  // reflashed until someone pressed Power (2026-11-06, esptool "No serial
  // data received"). The timer restarts instead, so after unplugging it runs
  // a full timeout at most. The screen simply stays as it was. Power still
  // sleeps on demand; the main-loop light sleep already stands down on USB
  // (HalPowerManager::lightSleep). Battery sleep is unchanged.
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs && gpio.isUsbConnectedCached()) {
    LOG_DBG("SLP", "Idle timeout on USB power: staying awake");
    lastActivityTime = millis();
  }
#endif
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  if (lowBatteryGuard.due(millis()) &&
      lowBatteryGuard.sample(millis(), powerManager.getBatteryPercentage(), gpio.isUsbConnected())) {
    LOG_INF("SLP", "Battery empty for %lu ms, sleeping before a brownout reset", LowBatteryGuard::SUSTAIN_MS);
    enterDeepSleep(true);
    return;
  }

  // A hold that woke the device must be released before it can count as a new
  // in-app long press. Otherwise a user who keeps holding after wake would put
  // the device straight back to sleep once allowSleepAt expires.
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  if (powerReleasedSinceWake && millis() >= allowSleepAt && gpio.isPressed(HalGPIO::BTN_POWER) &&
      gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
      mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  if (gpio.wasUsbStateChanged()) {
    activityManager.requestUpdate();
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;
  // Time blocked in the activity (e.g. a synchronous download) is not idle
  // time, so it is not counted toward auto-sleep.
  lastActivityTime += activityDuration;

  // Body complete: releases the slice hook's yield (see onEinkBusyWaitSlice).
  powerManager.noteMainLoopIteration();

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

#if FREEINK_DEVICE_PICCO
  // The panel stays powered between refreshes (owner ruling 2026-11-27, "Stay
  // powered", docs/menu-nav-lag-2026-11-27.md O5); power it down once two
  // seconds pass with no refresh. The due check is lock-free and false almost
  // always; the power-off itself needs the render lock, and if a render holds
  // it the next pass tries again. It is also false while the panel reads BUSY,
  // so this loop never starts a wait on a hung panel (HalDisplay.cpp).
  constexpr uint32_t PANEL_IDLE_POWER_OFF_MS = 2000;
  if (display.panelIdlePowerOffDue(PANEL_IDLE_POWER_OFF_MS)) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) display.powerOffIdlePanel();
  }
#endif

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (activityManager.skipLoopDelay()) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    const unsigned long idleMs = millis() - lastActivityTime;
    if (idleMs >= HalPowerManager::IDLE_LIGHT_SLEEP_MS) {
      // Idle: light-sleep between input polls instead of busy-delaying (same poll cadence).
      // Race-to-sleep: run the brief wake windows at normal clock, not LOW_POWER_FREQ.
      // The board's sleep-floor current is paid per-millisecond regardless of CPU
      // speed, so finishing the per-wake work ~16x faster and returning to sleep
      // costs less charge than stretching the window at 10 MHz (measured at 10 MHz:
      // 8.8 mA for 4.5 ms per wake). The downclock below only serves the pre-sleep
      // 100 Hz delay-poll phase. The lightSleep()-rejected fallback delay() then
      // also runs at normal clock, but that only happens when USB (externally
      // powered), WiFi, or a render Lock (full speed wanted anyway) is active.
      powerManager.setPowerSaving(false);
      if (gpio.isDebouncePending() || touchContactDown()) {
        // A raw button-state change is mid-debounce: commitment needs a second
        // matching sample, so poll again quickly instead of sleeping a slice —
        // a tap shorter than the 50 ms cadence would otherwise land in a single
        // sample and be dropped, and every press would commit a slice late.
        // A touch contact on the Picco polls fast for the same reason
        // (touchContactDown above).
        delayWallClock(10);
      } else if (!powerManager.lightSleep(gpio)) {
        // Light sleep declined = a render Lock, USB, or WiFi is active — the
        // chip is at full clock anyway, so poll at 100 Hz. A 50 ms cadence
        // here dropped sub-slice power taps (a press needs two samples >=5 ms
        // apart to commit), which made short-press sleep flaky during renders
        // — exactly when a render Lock forces this fallback.
        delayWallClock(10);
      }
    } else {
      // Response window after recent input: keep 100 Hz polling for snappy interaction,
      // but downclock once rapid-input bursts have settled — renders re-raise the clock
      // via HalPowerManager::Lock, so full speed only serves loop bookkeeping here
      if (idleMs >= HalPowerManager::IDLE_DOWNCLOCK_MS) {
        powerManager.setPowerSaving(true);
      }
      delayWallClock(10);
    }
  }
}
