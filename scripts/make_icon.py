#!/usr/bin/env python3
"""Generate assets/chaos-cpu.ico (multi-size, PNG-compressed) from
assets/chaos-cpu-icon.png.

The source art sits on a white glow/background: flood-fill from the image
border through transparent + near-white pixels and make that region fully
transparent (interior whites enclosed by dark artwork are untouched).
Then crop to the alpha bounding box, add transparent padding, square it,
and slice 16..256 px entries. Requires Pillow:  pip install pillow
"""
import io
import math
import struct
import sys
from collections import deque
from pathlib import Path

from PIL import Image


def flood_transparent(img: Image.Image) -> Image.Image:
    """Make border-connected transparent/near-white pixels fully transparent."""
    w, h = img.width, img.height
    data = bytearray(img.tobytes())  # RGBA, row-major
    visited = bytearray(w * h)
    q: deque[int] = deque()

    def is_bg(idx: int) -> bool:
        o = idx * 4
        a = data[o + 3]
        if a < 128:
            return True
        r, g, b = data[o], data[o + 1], data[o + 2]
        return r >= 235 and g >= 235 and b >= 235 and (max(r, g, b) - min(r, g, b)) <= 25

    def seed(idx: int) -> None:
        if not visited[idx] and is_bg(idx):
            visited[idx] = 1
            q.append(idx)

    for x in range(w):
        seed(x)
        seed((h - 1) * w + x)
    for y in range(h):
        seed(y * w)
        seed(y * w + w - 1)

    removed = 0
    while q:
        idx = q.popleft()
        o = idx * 4
        if data[o + 3] >= 128:  # was near-white: punch it out
            data[o + 3] = 0
            removed += 1
        x, y = idx % w, idx // w
        for nidx in (
            idx - 1 if x > 0 else -1,
            idx + 1 if x < w - 1 else -1,
            idx - w if y > 0 else -1,
            idx + w if y < h - 1 else -1,
        ):
            if nidx >= 0 and not visited[nidx] and is_bg(nidx):
                visited[nidx] = 1
                q.append(nidx)
    print(f"flood-fill: made {removed} near-white background pixels transparent")
    return Image.frombytes("RGBA", (w, h), bytes(data))

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "assets" / "chaos-cpu-icon.png"
CROPPED = ROOT / "assets" / "chaos-cpu-icon-cropped.png"
OUT = ROOT / "assets" / "chaos-cpu.ico"
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


def main() -> int:
    if not SRC.exists():
        print(f"missing {SRC}", file=sys.stderr)
        return 1
    img = flood_transparent(Image.open(SRC).convert("RGBA"))
    bbox = img.getchannel("A").getbbox()
    if bbox is None:
        print("image has no visible content", file=sys.stderr)
        return 1
    # Pad bbox by 2% of the longer side, clamp to image, then square it
    # with an extra 8% transparent inset so the silhouette never touches
    # the icon edges.
    pad = max(4, int(0.02 * max(bbox[2] - bbox[0], bbox[3] - bbox[1])))
    left = max(0, bbox[0] - pad)
    upper = max(0, bbox[1] - pad)
    right = min(img.width, bbox[2] + pad)
    lower = min(img.height, bbox[3] + pad)
    side = math.ceil(max(right - left, lower - upper) * 1.08)
    cx, cy = (left + right) // 2, (upper + lower) // 2
    square = Image.new("RGBA", (side, side), (0, 0, 0, 0))
    cropped = img.crop((left, upper, right, lower))
    square.paste(cropped, ((side - cropped.width) // 2, (side - cropped.height) // 2), cropped)
    square.save(CROPPED)
    print(f"source {img.width}x{img.height} bbox={bbox} -> squared {side}x{side}")

    # Tiny entries (tray 16/20px) use a center crop of the chip so the
    # subject stays recognizable; larger entries use the full artwork.
    side_px = square.width
    center = square.crop(
        (int(side_px * 0.16), int(side_px * 0.24), int(side_px * 0.85), int(side_px * 0.87))
    )

    entries = []
    payload = bytearray()
    header_size = 6 + 16 * len(SIZES)
    offset = header_size
    for size in SIZES:
        src_img = center if size <= 24 else square
        resized = src_img.resize((size, size), Image.LANCZOS)
        buf = io.BytesIO()
        resized.save(buf, format="PNG")
        data = buf.getvalue()
        entries.append(
            struct.pack(
                "<BBBBHHII",
                0 if size == 256 else size,
                0 if size == 256 else size,
                0,  # palette
                0,  # reserved
                1,  # planes
                32,  # bit count
                len(data),
                offset,
            )
        )
        payload.extend(data)
        offset += len(data)
        print(f"  {size:>3}px  png={len(data):>7} bytes")

    ico = struct.pack("<HHH", 0, 1, len(SIZES)) + b"".join(entries) + payload
    OUT.write_bytes(ico)
    print(f"wrote {OUT} ({len(ico)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
