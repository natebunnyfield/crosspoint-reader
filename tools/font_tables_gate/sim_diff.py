"""Count differing pixels between same-named BMPs in two directories.

    python3 sim_diff.py DIR_A DIR_B

Exit 0 only when every pair has the same size and zero differing pixels.
"""
import sys
from pathlib import Path

from PIL import Image, ImageChops

a_dir, b_dir = Path(sys.argv[1]), Path(sys.argv[2])
bad = 0
for a in sorted(a_dir.glob("*.bmp")):
    b = b_dir / a.name
    if not b.exists():
        print(f"{a.name}: missing in {b_dir}")
        bad += 1
        continue
    ia, ib = Image.open(a).convert("RGB"), Image.open(b).convert("RGB")
    if ia.size != ib.size:
        print(f"{a.name}: size {ia.size} vs {ib.size}")
        bad += 1
        continue
    diff = ImageChops.difference(ia, ib).convert("L").point(lambda v: 255 if v else 0)
    n = sum(1 for v in diff.getdata() if v)
    dark = sum(1 for v in ia.convert("L").getdata() if v < 128)
    print(f"{a.name}: {ia.size[0]}x{ia.size[1]}, {n} differing pixels ({dark} dark pixels in A)")
    bad += n != 0
sys.exit(1 if bad else 0)
