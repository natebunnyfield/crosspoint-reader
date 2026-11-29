# Cutting a release without touching the Mac

Owner ask, 2026-09-05: "make an applescript to cut releases without me running
anything". This is the firmware twin of the simulator's
`ios/deploy.applescript`, and it works the same way: an AppleScript hands a
wrapper to Terminal.app, the wrapper pulls, bumps, builds, verifies, tags and
publishes, and the result lands on the phone as an ntfy notification.

## One command

```bash
ssh <your-mac> 'osascript ~/src/crosspoint-reader/scripts/release.applescript'
```

As an iOS Shortcut, one action: **Run Script Over SSH** with that `osascript`
line. Pin it next to "X3 Deploy". Nothing else to type: if the current version
is already tagged, the wrapper bumps the patch number itself.

Variants, passed as KEY=VALUE arguments (they reach the wrapper through `env`):

```bash
osascript scripts/release.applescript "CROSSPOINT_DRY_RUN=1"     # build + verify, no tag, no publish
osascript scripts/release.applescript "CROSSPOINT_AUTO_BUMP=0"   # refuse if the tag exists, like release.sh alone
```

## What the wrapper does

`scripts/release-from-repo.sh`, in order, refusing loudly at each step:

1. **Checkout.** `~/src/crosspoint-reader` (override with
   `CROSSPOINT_FIRMWARE_DIR`), origin must be the fork, tree must be clean,
   `main` is pulled `--ff-only`.
2. **Toolchain.** Finds `pio` in the usual install locations if the shell
   lacks it; needs `gh` logged in.
3. **Disk.** Under 6 GB free (`CROSSPOINT_MIN_FREE_GB`), it deletes the two
   regenerable build trees, `.pio/build` and `~/.platformio/build_cache`,
   before building. The 2026-09-05 release died on "No space left on device"
   in exactly that state.
4. **Version.** If `platformio.ini`'s version is already tagged, it bumps the
   patch number (`1.5.23-BD` -> `1.5.24-BD`), writes the usual history note
   above the version line, commits `chore(release): old -> new` with the
   commits since the old tag in the body, and pushes `main`. So every firing
   cuts the next patch release of whatever `main` holds.
5. **Release.** `./scripts/release.sh`, unchanged: build `gh_release`, verify
   the image against the source (B-033, B-046), tag with the full version
   string, publish with `gh release create`.

Every refusal and the final result go to the same ntfy topic the iOS deploy
uses, so the phone sees "published" with the release URL, "refused" with the
reason, or "failed" with the step.

## One-time setup on the Mac

The same as for the iOS deploy: allow the SSH-launched `osascript` to control
Terminal under Privacy & Security > Automation (the prompt appears on the
Mac's screen the first time), and the Mac must be logged in and unlocked when
you fire.

## Or from anywhere, without the Mac at all

The same wrapper runs on a hosted runner as **Cut release**
(`.github/workflows/cut-release.yml`), with the licensed editor faces fetched
from the private fonts mirror the way Compile Release does. Anything with `gh`
can fire it, a Claude session included:

```bash
gh workflow run cut-release.yml --repo natebunnyfield/crosspoint-reader
gh workflow run cut-release.yml --repo natebunnyfield/crosspoint-reader -f dry_run=true
```

Same bump, same `release.sh`, same ntfy result on the phone. The bump commit
and the tag are pushed with the workflow's own token, so they do not trigger
CI; the release build is the check. A dry run bumps nothing and pushes nothing:
`release.sh --dry-run` tolerates an already-tagged version so the path can be
rehearsed on `main` as it stands.

## 2026-11-29: what stopped the first cut in 81 days, and what fixed it

1.5.34-BD was cut by the hosted **Cut release** on 2026-11-29, the first
release since 1.5.33-BD (2026-09-08). Two dry runs failed first. Both causes
would stop the Mac path too, and both are fixed:

- **The licensed editor-face headers were stale.** `EpdFontData` gained fields
  on 2026-11-08 (batch 3, `c484dc72b`) and the tracked headers were regenerated
  then. The gitignored commercial ones (`pragmatapro_*.h`, `nittitypewriter_*.h`)
  were not, on this Mac or in the private mirror (last touched 2026-09-14), so
  the release build died with `cannot convert 'std::nullptr_t' to 'uint16_t'`
  in every one of them. All 48 (12 and 14 pt, four styles, 1x/2x/3x) were
  regenerated from the same sources with the PragmataPro and NittiTypewriter
  sections of `lib/EpdFont/scripts/convert-builtin-fonts.sh` at `d33bcb93c`, and
  the 48 files were replaced in `natebunnyfield/crosspoint-local-fonts`
  (headers only; `ios/setup-local-fonts-repo.sh` was not run, so no key was
  rotated). **Any change to `EpdFontData` or to `fontconvert.py`'s output must
  regenerate these and update the mirror the same day**; nothing gates it
  except a release build. The primary checkout on `soup` still holds the
  August headers.
- **`fontconvert.py --zopfli` needs the `zopfli` Python package**, which is in
  neither `requirements.txt`, the default Python on `soup`, nor the shared
  type-tools environment. The regeneration used a throwaway venv (Python
  3.15.2, fontTools 4.69.1, freetype-py 2.5.1, zopfli 0.4.3).
- **A host test had been failing on Linux since 2026-11-08** and `release.sh`
  runs the host suite: `CssManifestCap.AManifestOfThousandsOfStylesheetsStopsAtTheCap`
  bound `ContentOpfParser`'s reference member to a dead temporary. Fixed in
  `1919058d0` (test only). `test/content_opf_parser` constructs the parser from
  two `""` literals the same way; it passes on both platforms and was left.

`main`'s CI (build) was red before this and still is, in jobs `release.sh`
does not run. Measured at `d33bcb93c`: cppcheck (12 low findings, the same 12
as at `f42b03cae`); the stack frame budget (four allowlisted frames grown and
three over budget, as at `f42b03cae`, with `BookMetadataCache::buildBookBin`
now 656 B against 624 B then); clang-format on `src/SettingsList.h` (from
`d47a4cd8b`/`66b5f0ebc`, 2026-11-27).

The same day's TestFlight builds (X3 build 385, Picco build 23) were made from
a clean firmware worktree at `d33bcb93c`. The X3 deploy needs all four of
`CROSSPOINT_SEED_FONTS_DIR` (the primary checkout's `fs_/fonts`),
`CROSSPOINT_MARKETING_VERSION=0.1.1`, `CROSSPOINT_FIRMWARE_DIR` and
`CROSSPOINT_PRIVATE_FONTS_DIRS`; without the first it stops at Configure.
