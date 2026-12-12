import os
import sys

from PIL import Image, ImageDraw, ImageFilter, ImageFont

BLURPLE = (88, 101, 242)
BLURPLE_DARK = (71, 82, 196)
BG_DARK = (30, 31, 34)
BG_DARKER = (17, 18, 20)
TEXT = (242, 243, 245)
MUTED = (181, 186, 193)

FONT_CANDIDATES = [
    r"C:\Windows\Fonts\arialbd.ttf",
    r"C:\Windows\Fonts\segoeuib.ttf",
    r"C:\Windows\Fonts\seguiemj.ttf",
    r"C:\Windows\Fonts\arial.ttf",
]


def font(size):
    for path in FONT_CANDIDATES:
        if os.path.exists(path):
            try:
                return ImageFont.truetype(path, size)
            except OSError:
                pass
    return ImageFont.load_default()


def vgradient(w, h, top, bottom):
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        t = y / max(1, h - 1)
        color = tuple(int(top[i] + (bottom[i] - top[i]) * t) for i in range(3))
        for x in range(w):
            px[x, y] = color
    return img


def rounded_rect(size, radius, top, bottom):
    img = vgradient(size[0], size[1], top, bottom).convert("RGBA")
    mask = Image.new("L", size, 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, size[0] - 1, size[1] - 1],
                                          radius=radius, fill=255)
    img.putalpha(mask)
    return img


def voice_bars(draw, cx, cy, color, scale):
    heights = [22, 42, 66, 42, 22]
    width = int(8 * scale)
    gap = int(7 * scale)
    total = len(heights) * width + (len(heights) - 1) * gap
    x = cx - total // 2
    for h in heights:
        hh = int(h * scale)
        draw.rounded_rectangle([x, cy - hh // 2, x + width, cy + hh // 2],
                               radius=width // 2, fill=color)
        x += width + gap


def bubble(draw, box, color, tail=1.0):
    x0, y0, x1, y1 = box
    r = int((x1 - x0) * 0.22)
    draw.rounded_rectangle([x0, y0, x1, y1], radius=r, fill=color)
    t = int((x1 - x0) * 0.10 * tail)
    bx = x0 + int((x1 - x0) * 0.24)
    by = y1 - 1
    draw.polygon([(bx, by), (bx + t * 2, by), (bx + t, by + t)], fill=color)


def make_icon():
    s = 512
    ss = 2
    img = vgradient(s * ss, s * ss, BG_DARK, BG_DARKER).convert("RGBA")
    glow = Image.new("RGBA", (s * ss, s * ss), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([s * ss // 2 - 260 * ss, s * ss // 2 - 260 * ss,
                s * ss // 2 + 260 * ss, s * ss // 2 + 260 * ss],
               fill=BLURPLE + (70,))
    glow = glow.filter(ImageFilter.GaussianBlur(60 * ss))
    img = Image.alpha_composite(img, glow)

    tile = rounded_rect((400 * ss, 400 * ss), 92 * ss, BLURPLE, BLURPLE_DARK)
    img.paste(tile, (s * ss // 2 - 200 * ss, s * ss // 2 - 200 * ss), tile)

    draw = ImageDraw.Draw(img)
    bubble(draw, [s * ss // 2 - 120 * ss, s * ss // 2 - 105 * ss,
                  s * ss // 2 + 120 * ss, s * ss // 2 + 70 * ss],
           (255, 255, 255, 255))
    voice_bars(draw, s * ss // 2, s * ss // 2 - 18 * ss, BLURPLE, ss)

    img = img.resize((s, s), Image.LANCZOS).convert("RGB")
    return img


def make_pic1():
    w, h = 1920, 1080
    img = vgradient(w, h, (24, 25, 28), (12, 13, 15)).convert("RGBA")

    glow = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    gd = ImageDraw.Draw(glow)
    gd.ellipse([w // 2 - 700, h // 2 - 520, w // 2 + 700, h // 2 + 520],
               fill=BLURPLE + (90,))
    glow = glow.filter(ImageFilter.GaussianBlur(220))
    img = Image.alpha_composite(img, glow)

    tile = rounded_rect((260, 260), 62, BLURPLE, BLURPLE_DARK)
    img.paste(tile, (w // 2 - 130, h // 2 - 330), tile)

    draw = ImageDraw.Draw(img)
    bubble(draw, [w // 2 - 72, h // 2 - 272, w // 2 + 72, h // 2 - 168],
           (255, 255, 255, 255))
    voice_bars(draw, w // 2, h // 2 - 220, BLURPLE, 1.6)

    title = "Discord Lite"
    sub = "Rich Presence  ·  Voice  ·  Web UI"
    foot = "PS4 Homebrew  ·  DISC08090"
    tf = font(140)
    sf = font(52)
    ff = font(34)
    tw = draw.textlength(title, font=tf)
    draw.text(((w - tw) / 2, h // 2 - 20), title, font=tf, fill=TEXT)
    sw = draw.textlength(sub, font=sf)
    draw.text(((w - sw) / 2, h // 2 + 150), sub, font=sf, fill=MUTED)
    fw = draw.textlength(foot, font=ff)
    draw.text(((w - fw) / 2, h // 2 + 240), foot, font=ff, fill=(120, 125, 135))

    draw.line([w // 2 - 260, h // 2 + 215, w // 2 + 260, h // 2 + 215],
              fill=(60, 63, 70), width=2)
    return img.convert("RGB")


def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(outdir, exist_ok=True)
    icon = make_icon()
    icon.save(os.path.join(outdir, "icon0.png"))
    pic = make_pic1()
    pic.save(os.path.join(outdir, "pic1.png"))
    print("assets written to", outdir)


if __name__ == "__main__":
    main()
