"""Generates the 48x48 HOME-menu icon, the 256x128 banner and a short banner jingle."""
import math, struct, sys, wave
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter, ImageFont

OUT = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).parent)
NAVY_TOP, NAVY_BOT = (0x0a, 0x3d, 0x6e), (0x00, 0x2e, 0x56)  # e621 site background #002e56
LOGO = Path(__file__).parent / "source" / "e621-logo.png"  # official logo from e621.net/images/embed-logo.png


def logo(size):
    img = Image.open(LOGO).convert("RGBA")
    img = img.crop(img.getbbox())
    img.thumbnail((size, size), Image.LANCZOS)
    return img


def shadow(img, blur, alpha=150):
    sh = Image.new("RGBA", img.size, (0, 0, 0, 0))
    sh.putalpha(img.getchannel("A").point(lambda a: a * alpha // 255))
    return sh.filter(ImageFilter.GaussianBlur(blur))
GOLD, GOLD_DARK = (0xfc, 0xb3, 0x28), (0xc8, 0x82, 0x0a)


def font(size):
    for name in ("seguibl.ttf", "arialbd.ttf", "segoeuib.ttf"):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            pass
    return ImageFont.load_default()


def gradient(w, h, top, bot):
    img = Image.new("RGBA", (w, h))
    d = ImageDraw.Draw(img)
    for y in range(h):
        t = y / max(1, h - 1)
        d.line([(0, y), (w, y)], fill=tuple(int(a + (b - a) * t) for a, b in zip(top, bot)) + (255,))
    return img


def paw(draw, cx, cy, s, fill):
    """Paw print centred at (cx, cy); s = pad radius."""
    draw.ellipse([cx - s * 1.25, cy - s * 0.55, cx + s * 1.25, cy + s * 1.45], fill=fill)
    for dx, dy, r in ((-1.55, -1.05, 0.52), (-0.6, -1.85, 0.55), (0.6, -1.85, 0.55), (1.55, -1.05, 0.52)):
        x, y, rr = cx + dx * s, cy + dy * s, r * s
        draw.ellipse([x - rr, y - rr * 1.15, x + rr, y + rr * 1.15], fill=fill)


def make_icon():
    S = 48 * 8
    bg = gradient(S, S, NAVY_TOP, NAVY_BOT)
    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, S - 1, S - 1], radius=S // 6, fill=255)
    icon = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    icon.paste(bg, (0, 0), mask)
    lg = logo(int(S * .94))
    pos = ((S - lg.width) // 2, (S - lg.height) // 2)
    pad = Image.new("RGBA", (S, S), (0, 0, 0, 0)); pad.paste(lg, pos)
    sh = shadow(pad, 10); icon.alpha_composite(sh, (6, 8)) if False else None
    icon = Image.alpha_composite(icon, Image.composite(sh, Image.new("RGBA", (S, S)), mask))
    icon = Image.alpha_composite(icon, Image.composite(pad, Image.new("RGBA", (S, S)), mask))
    icon.resize((48, 48), Image.LANCZOS).save(OUT / "icon.png")


def make_banner():
    W, H = 256, 128
    # 3DS banner model shows the image on a card; keep content inside safe area.
    SS = 4
    img = Image.new("RGBA", (W * SS, H * SS), (0, 0, 0, 0))
    card = gradient(W * SS, int(H * SS * .82), NAVY_TOP, NAVY_BOT)
    mask = Image.new("L", card.size, 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, card.width - 1, card.height - 1], radius=40, fill=255)
    top = (H * SS - card.height) // 2
    img.paste(card, (0, top), mask)
    d = ImageDraw.Draw(img)
    d.rounded_rectangle([6, top + 6, card.width - 7, top + card.height - 7], radius=36, outline=GOLD, width=10)

    # scatter of faint paws (composited so they blend instead of overwriting alpha)
    deco = Image.new("RGBA", img.size, (0, 0, 0, 0))
    dd = ImageDraw.Draw(deco)
    for x, y, s in ((930, top + 90, 20), (975, top + 300, 26)):
        paw(dd, x, y, s, (255, 255, 255, 30))
    deco.putalpha(Image.composite(deco.getchannel("A"), Image.new("L", img.size, 0), img.getchannel("A")))
    img = Image.alpha_composite(img, deco)
    d = ImageDraw.Draw(img)

    lg = logo(int(card.height * 1.0))
    ly = top + (card.height - lg.height) // 2
    img.alpha_composite(shadow(lg, 8), (40 + 6, ly + 8))
    img.alpha_composite(lg, (40, ly))
    d = ImageDraw.Draw(img)
    f1, f2 = font(150), font(44)
    tx = 40 + lg.width + 20
    d.text((tx, top + 40), "e621", font=f1, fill=(255, 255, 255))
    d.text((tx + 8, top + 230), "Browser for 3DS", font=f2, fill=GOLD)
    img.resize((W, H), Image.LANCZOS).save(OUT / "banner.png")


def make_jingle():
    rate, notes = 22050, [(659.25, .11), (783.99, .11), (1046.5, .30)]
    frames = bytearray()
    for f, dur in notes:
        n = int(rate * dur)
        for i in range(n):
            env = min(1, i / 200) * math.exp(-3.5 * i / n)
            v = env * (math.sin(2 * math.pi * f * i / rate) + .3 * math.sin(4 * math.pi * f * i / rate))
            frames += struct.pack("<h", int(v * 9000))
    with wave.open(str(OUT / "banner.wav"), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate); w.writeframes(bytes(frames))


def make_logo3d():
    """Source image for the 3D banner: official logo on top, gap, gold subtitle below
    (tools/blender_banner.py splits them at the gap and voxelizes both)."""
    lg = logo(900)
    f = font(150)
    tw = int(ImageDraw.Draw(lg).textlength("BROWSER", font=f))
    W = max(lg.width, tw) + 40
    img = Image.new("RGBA", (W, lg.height + 120 + 190), (0, 0, 0, 0))
    img.alpha_composite(lg, ((W - lg.width) // 2, 0))
    ImageDraw.Draw(img).text(((W - tw) // 2, lg.height + 120), "BROWSER", font=f, fill=GOLD + (255,))
    img.save(OUT / "banner_logo_3d.png")


if __name__ == "__main__":
    make_icon(); make_banner(); make_jingle(); make_logo3d()
    print("art written to", OUT)
