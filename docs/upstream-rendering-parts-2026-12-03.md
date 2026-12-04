# Upstream rendering parts: renders and ruling (2026-12-03/04)

Owner asked to see each part of upstream `0305aaa67` ("Improve epub rendering") and `072b6fc74`
(line spacing as a percentage of font size) before deciding. Renders were made in a throwaway
worktree off `origin/main` `e8b22ced1`, each part ported by hand behind a runtime switch (switches
off matched Now on the page checked), desktop simulator, fresh card per run, one real book page per
part. Page shown to the owner: claude.ai artifact 3VemAX7Lewi7exwd2b1W6h ("Upstream Rendering Parts").

**Owner ruling 2026-12-04, verbatim: "only keep line spacing".** `072b6fc74` TAKE; every part of
`0305aaa67` SKIP (drop caps, small caps, heading sizes, borders, table sizing, and the parts below
that had no picture), with follow-ups that only serve them.

| Part | Page | What changes | Main conflicts | Cost |
|---|---|---|---|---|
| Small caps | Alice ch. 1, "Orange Marmalade" | bold small caps, nothing else moves | SD-font and hi-res measuring not ported; Standard Ebooks heading small caps use selectors the fork drops | ~150 lines |
| Heading sizes | Swiss Family Robinson ch. I | title and "CHAPTER I" 14 -> 18 pt (cap), h3 16 pt | Line Grid, half-line gap cap, built-in sizes stop at 18 pt, keep-2/2 | medium; large for per-word and SD sizes |
| Drop caps | same | 3-line "A", text wrapped beside it | fork drops `:` selectors; separate Knuth-Plass passes; holdback can split letter from its lines | ~250 lines |
| Borders | Urban Homestead, tire caddy box | frame, open at the page break | page-top collapse squeezes the top edge; gap cap eats padding; dotted/dashed/double draw solid | ~200 lines |
| Tables | Wingspan board table (Now only) | not drawn | upstream changed an engine the fork replaced; the fork already sizes columns from content | large, mostly duplicate |

Not pictured, also in `0305aaa67`: richer CSS selectors (ids, compound, descendant, child,
source-order cascade), page-break CSS, keep-heading-with-next and its own widow/orphan carry,
`white-space: pre`, `<br>` spacing, `<small>`/`<big>`, a U+02BB fallback. Upstream page element
numbers 4 and 5 collide with the fork's.

## Line spacing (`072b6fc74`), Edgar 14, measured pitch

| Fork setting | Fork pitch | Upstream nearest | Upstream pitch | Effect |
|---|---|---|---|---|
| Tight | 36 px | +20% | 35 px | 20 lines/page either way |
| Normal | 38 px | +30% | 38 px | identical page |
| Widest | 55 px | +75% (max) | 51 px | 14 lines -> 15 |

Conflicts: the fork builds every family to the same line height per size (`sd-fonts.yaml:438`);
upstream computes from nominal point size, so two families at one size get different spacing. The
fork's 5-step ramp (0.95-1.45, widening steps) becomes upstream's 7 near-even steps. At 0% and +10%
lines can be shorter than their glyphs; upstream added a guard keeping rules and boxes below the last
line's glyphs, which the fork needs too. Every section rebuilds; the clipping layout signature
needs a bump. Code ~60 lines.

Limits: no device run; one page per part; only line spacing was seen in Edgar; upstream's own
build was never run, so the With pictures are a reading of its code.
