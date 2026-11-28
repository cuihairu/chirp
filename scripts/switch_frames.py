"""Terminal-style frame rendering + ffmpeg GIF stitching (for config switch effect evidence).

Only stateless utility functions live here: render (text, color) lines into a terminal-style PNG, then
stitch the off/on frames into a looping GIF. The **authenticity** of the evidence content comes from the
caller — this module is not responsible for fabricating any copy.

Usage:
  from switch_frames import render_frame, stitch_gif, BG, PROMPT, TEXT, ERROR
"""

import shutil
import subprocess
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
W, H = 900, 430
BG = "#1e1e28"
PROMPT = "#7ec699"
TEXT = "#e6e6e6"
ERROR = "#e57373"
# DejaVu has no CJK glyphs (they render as tofu blocks) — frame text is always ASCII.
COLUMNS = 104


def textwrap(text, width=COLUMNS):
    out = []
    for chunk in str(text).split("\n"):
        while len(chunk) > width:
            out.append(chunk[:width])
            chunk = chunk[width:]
        out.append(chunk)
    return out


def render_frame(lines, path, width=W, height=H):
    """lines: [(text, color), ...]; overlong lines wrap automatically, anything beyond the canvas is clipped."""
    img = Image.new("RGB", (width, height), BG)
    draw = ImageDraw.Draw(img)
    font = ImageFont.truetype(FONT, 15)
    x, y = 18, 16
    for text, color in lines:
        for row in textwrap(text):
            if y > height - 20:
                break
            draw.text((x, y), row, font=font, fill=color)
            y += 22
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path)
    return path


def stitch_gif_many(pngs, gif_path, framerate="0.6"):
    """Stitch N frames into a looping GIF; frames play in order (0.6 frames/second).

    pngs is a list of at least 2 PNG paths (any length; 3-state enum switches go through here too).
    """
    pngs, gif_path = [Path(p) for p in pngs], Path(gif_path)
    if len(pngs) < 2:
        raise ValueError("need at least two frames")
    seq = pngs[0].parent / f".seq-{gif_path.stem}"
    shutil.rmtree(seq, ignore_errors=True)
    seq.mkdir()
    for i, png in enumerate(pngs, start=1):
        shutil.copyfile(png, seq / f"{i:02d}.png")
    try:
        subprocess.run(
            [
                "ffmpeg", "-y", "-loglevel", "error", "-framerate", framerate,
                "-i", str(seq / "%02d.png"),
                "-filter_complex", "split[a][b];[a]palettegen[p];[b][p]paletteuse",
                "-loop", "0", str(gif_path),
            ],
            check=True,
        )
    finally:
        shutil.rmtree(seq, ignore_errors=True)
    return gif_path


def stitch_gif(off_png, on_png, gif_path, framerate="0.6"):
    """Stitch the off/on frames into a looping GIF; frames alternate (0.6 frames/second)."""
    return stitch_gif_many([off_png, on_png], gif_path, framerate)
