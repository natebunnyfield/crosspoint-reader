# Upstream 0527d0eab (UI font hinting) -- Now vs With, 2026-12-04

Now = origin/main 804ec6568. With = same plus the hand-port below. Sim: desktop `-e simulator`
(simulator lib = the key-paste sibling worktree, 11a68d36, used for both builds).

## What 0527d0eab does (upstream)
1. UI faces (Ubuntu -> Ubuntu Sans, Noto fallbacks) cut from SemiBold(650)/ExtraBold(800) variable instances.
2. `--force-autohint` added to every UI font cut (FreeType auto-hinter, steadier stems).
3. 1-bit threshold in fontconvert.py raised from "any 2+" to "6+ of 15" (about 38% coverage).
4. Unmapped TAB emitted as an empty glyph with the space advance.
5. Regenerated headers, licence text.

## What I ported (fork diverges: Ubuntu is gone; chrome is Libre Franklin, Noto Sans is only the coverage fallback)
- `--force-autohint` on the whole chrome matrix: librefranklin + notosans, 8/10/12 pt, regular/bold (1x),
  plus librefranklin 2x companions (the sim blits those). 3x tier not regenerated (not used by this build).
- Same flag added to the two generator lines in convert-builtin-fonts.sh.
## Not ported
- SemiBold/ExtraBold weights (no such static sources in the fork; would be a new design choice).
- 1-bit threshold (chrome is 2-bit here; branch is not reached). TAB glyph (not a rendering change).
Consequence: With shows the hinting effect alone, not the heavier weight upstream also ships.

## Method
Fresh empty `fs_/` per run; script holds BACK through boot to reach Home; 9x RIGHT to Settings, CONFIRM;
CONFIRM on Reader Font (FontSelect picker). `CROSSPOINT_SIM_GRAIN_SEED=1` pinned: without it two Now runs differ
on ~308,000 pixels (panel grain). With it, Now vs Now = 0 px on all three screens (checked).
Shots are 480x800 (the sim downsamples its 2x render to logical size). Run script: ../run.sh.

## Pixel diff (Now vs With, pixels with any channel different, of 384,000)
| screen | differing px | bbox |
|---|---|---|
| Home | 2,205 | (49,186)-(401,784) |
| Settings list | 4,915 | (20,54)-(460,784) |
| Reader Font picker | 981 | (14,54)-(451,784) |

Visible difference: same letterforms and widths; With has crisper, slightly thinner horizontal strokes
and a few shifted glyph edges (see crop3x-*.png: Now left, With right). Subtle.

## Limits
- Only the hinting is tested; upstream's weight change is the larger visual change and is absent.
- Sim is a 2x render downsampled to 480x800, not device pixels; 2-bit AA and the phosphor theme were left
  at sim defaults, so device e-ink may differ.
- "Option popup" = the Reader Font picker (no true popup found on this build in Settings).
- 3 screens, one seed, one run each.

Page shown to the owner: claude.ai artifact F314cDetkPRK7oBdF5EYip ("UI Font Hinting"). Ruling pending.
