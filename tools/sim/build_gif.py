#!/usr/bin/env python3
"""Assemble the PPM frames written by the simulator into docs/demo.gif,
shown on the display of the dongle photo (dongle.png).

Usage: build_gif.py <frames_dir> <output.gif> [plug]
The frames_dir holds NNNN.ppm files and a manifest.txt ("file duration_ms").
With "plug" the GIF starts with the cap being pulled off and the stick being
plugged into a computer, display still dark.
"""
import os, sys
from PIL import Image, ImageChops, ImageDraw

frames_dir, out = sys.argv[1], sys.argv[2]
plug = len(sys.argv) > 3 and sys.argv[3] == "plug"

# dongle.png: product photo, landscape, display glass blank.
# The 160x80 screen is drawn 2x; the photo is scaled so that this fills the
# panel's active area (SCREEN = left, top, height in photo pixels).
SCALE = 2
SCREEN = (123, 54, 138)

photo = Image.open(os.path.join(os.path.dirname(__file__), "dongle.png")).convert("RGB")
k = 80 * SCALE / SCREEN[2]
photo = photo.resize((round(photo.width * k), round(photo.height * k)), Image.LANCZOS)
box = (round(SCREEN[0] * k), round(SCREEN[1] * k))
box += (box[0] + 160 * SCALE, box[1] + 80 * SCALE)
glass = photo.crop(box)

# ---- optional intro: cap off, plug in -------------------------------------
# Photo pixels (before scaling): the cap starts at CAP_X; through it one sees
# the body's neck and the metal plug, which stay when the cap is gone.
CAP_X = 543
NECK = (543, 22, 587, 228)
PLUG = (587, 40, 733, 203)
HOST_W = 150            # the computer the stick ends up in, at the right edge

def sc(v):
    return round(v * k)

def make_layers():
    """The stick without its cap, and the cap alone (RGBA)."""
    W, H = photo.size
    keep = Image.new("L", (W, H), 0)            # what stays of the right part
    d = ImageDraw.Draw(keep)
    d.rectangle((0, 0, sc(CAP_X) - 1, H), fill=255)
    for box in (NECK, PLUG):
        d.rectangle((sc(box[0]), sc(box[1]), sc(box[2]) - 1, sc(box[3]) - 1), fill=255)
    bare = Image.composite(photo, Image.new("RGB", (W, H), "white"), keep)

    # the cap: opaque plastic outside, a light haze over neck and plug
    alpha = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(alpha)
    d.rectangle((sc(CAP_X), 0, W, H), fill=255)
    cap = photo.copy()
    haze = Image.new("RGB", (W, H), (236, 239, 242))
    for box in (NECK, PLUG):
        b = (sc(box[0]), sc(box[1]), sc(box[2]) - 1, sc(box[3]) - 1)
        d.rectangle(b, fill=70)
        cap.paste(haze.crop(b), b[:2])
    cap.putalpha(alpha)
    return bare, cap

def make_host():
    """Edge of a computer, seen from above: a plain aluminium slab."""
    H = photo.height
    host = Image.new("RGB", (HOST_W, H))
    d = ImageDraw.Draw(host)
    for y in range(H):
        g = 205 - 30 * y // H
        d.line((0, y, HOST_W, y), fill=(g, g + 2, g + 6))
    d.line((0, 0, 0, H), fill=(120, 123, 130), width=2)       # the edge
    d.line((2, 0, 2, H), fill=(232, 234, 238))                # its highlight
    return host

def scene(shift, cap_dx, host_x):
    """Canvas with the stick moved right by shift, the cap by cap_dx more."""
    img = Image.new("RGB", photo.size, "white")
    img.paste(bare, (shift, 0))
    if cap_dx is not None:
        img.paste(cap, (shift + cap_dx, 0), cap)
    if host_x < photo.width:
        img.paste(host, (host_x, 0))
    return img

intro, intro_durs = [], []
if plug:
    bare, cap = make_layers()
    host = make_host()
    W = photo.width
    end_shift = W - HOST_W - sc(PLUG[0])        # the plug ends up inside the host
    N = 7
    intro.append(scene(0, 0, W)); intro_durs.append(700)
    for i in range(1, N + 1):                   # cap slides off, speeding up
        intro.append(scene(0, round((W - sc(CAP_X)) * (i / N) ** 2), W))
        intro_durs.append(40)
    intro_durs[-1] = 250
    for i in range(1, N + 1):                   # stick meets computer, slowing down
        t = 1 - (1 - i / N) ** 2
        intro.append(scene(round(end_shift * t), None, W - round(HOST_W * t)))
        intro_durs.append(40)
    intro_durs[-1] = 500
    photo = intro[-1]                           # the rest plays in this scene
    box = (box[0] + end_shift, box[1], box[2] + end_shift, box[3])

screens, durs = [], []
for line in open(os.path.join(frames_dir, "manifest.txt")):
    name, ms = line.split()
    im = Image.open(os.path.join(frames_dir, name)).convert("RGB")
    im = im.resize((im.width * SCALE, im.height * SCALE), Image.NEAREST)
    screens.append(ImageChops.screen(glass, im))   # lit pixels on dark glass
    durs.append(int(ms))

# One shared palette, so nothing flickers: half photo, half screens.
n = max(1, len(screens) * glass.width * glass.height // (photo.width * photo.height))
sheet = Image.new("RGB", (photo.width, photo.height * n + glass.height * len(screens)))
for i in range(n):
    sheet.paste(photo, (0, i * photo.height))
for i, s in enumerate(screens):
    sheet.paste(s, (0, photo.height * n + i * glass.height))
pal = sheet.quantize(256, method=Image.MEDIANCUT, dither=Image.NONE)

base = photo.quantize(palette=pal, dither=Image.FLOYDSTEINBERG)
# moving frames without dithering: it would not be seen and costs size
frames = [im.quantize(palette=pal, dither=Image.NONE) for im in intro]
if frames:
    frames[0] = intro[0].quantize(palette=pal, dither=Image.FLOYDSTEINBERG)
    frames[-1] = base
durs = intro_durs + durs
for s in screens:
    f = base.copy()
    f.paste(s.quantize(palette=pal, dither=Image.NONE), box[:2])
    frames.append(f)

frames[0].save(out, save_all=True, append_images=frames[1:],
               duration=durs, loop=0, optimize=False)
print("wrote %s  %dx%d  %d KB  %d frames  %d ms"
      % (out, photo.width, photo.height, os.path.getsize(out) // 1024,
         len(frames), sum(durs)))
