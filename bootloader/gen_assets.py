#!/usr/bin/env python3
"""Generate antialiased bitmap fonts and RGBA icons for UniXNU v2.0 (1080x2340)."""
import math, pathlib
from PIL import Image, ImageDraw, ImageFont

FONT_BOLD = "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf"
FONT_REG  = "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"
OUT_HDR   = pathlib.Path("/mnt/games/cmi-ios27/work/unixnu-v2/UniXNUPkg/Library/UniXNULib/ThemeAssets.h")

def bake_font(ttf_path, size, name):
    font = ImageFont.truetype(ttf_path, size)
    ascent, descent = font.getmetrics()
    glyphs, blobs = [], bytearray()
    for cp in range(0x20, 0x7F):
        ch = chr(cp)
        adv = int(round(font.getlength(ch)))
        bb = font.getbbox(ch)
        if not bb or bb[2] <= bb[0] or bb[3] <= bb[1]:
            glyphs.append((0, 0, 0, 0, adv, 0))
            continue
        x0, y0, x1, y1 = bb
        w, h = x1 - x0, y1 - y0
        img = Image.new("L", (w, h), 0)
        ImageDraw.Draw(img).text((-x0, -y0), ch, fill=255, font=font)
        off = len(blobs)
        blobs.extend(img.tobytes())
        glyphs.append((w, h, x0, y0, adv, off))
    return {"name": name, "size": size, "height": ascent + descent, "ascent": ascent, "glyphs": glyphs, "blobs": bytes(blobs)}

def draw_rounded_grad_box(size, c_top, c_bot, radius, border_rgba=None):
    ss = 4
    S = size * ss
    R = radius * ss
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, S - 1, S - 1], radius=R, fill=255)
    grad = Image.new("RGBA", (S, S))
    px = grad.load()
    for y in range(S):
        t = y / max(S - 1, 1)
        r = int(c_top[0] + (c_bot[0] - c_top[0]) * t)
        g = int(c_top[1] + (c_bot[1] - c_top[1]) * t)
        b = int(c_top[2] + (c_bot[2] - c_top[2]) * t)
        a = int(c_top[3] + (c_bot[3] - c_top[3]) * t)
        for x in range(S):
            px[x, y] = (r, g, b, a)
    img.paste(grad, (0, 0), mask)
    if border_rgba:
        ImageDraw.Draw(img).rounded_rectangle([ss, ss, S - 1 - ss, S - 1 - ss], radius=R - ss, outline=border_rgba, width=ss * 2)
    return img, ss

def make_logo_unixnu(size=128):
    ss = 4
    S = size * ss
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    cx, cy = S // 2, S // 2
    def hex_pts(rad):
        return [(cx + rad * math.cos(math.radians(60 * i - 90)),
                 cy + rad * math.sin(math.radians(60 * i - 90))) for i in range(6)]
    outer = hex_pts(S * 0.43)
    mid   = hex_pts(S * 0.28)
    inner = hex_pts(S * 0.14)
    d.polygon(outer, fill=(14, 34, 52, 210), outline=(56, 210, 248, 255))
    for i in range(6):
        p0, p1 = outer[i], outer[(i + 1) % 6]
        d.line([p0, p1], fill=(120, 232, 255, 255), width=ss * 4)
        d.line([outer[i], mid[i]], fill=(56, 189, 248, 220), width=ss * 3)
        d.line([mid[i], mid[(i + 1) % 6]], fill=(180, 242, 255, 230), width=ss * 3)
    d.polygon(inner, fill=(56, 220, 255, 255))
    return img.resize((size, size), Image.Resampling.LANCZOS)

def make_icon_ios(size=96):
    img, ss = draw_rounded_grad_box(size, (59, 130, 246, 255), (99, 102, 241, 255), 22, (147, 197, 253, 180))
    S = size * ss
    d = ImageDraw.Draw(img)
    # Clean crisp Apple-like silhouette
    d.ellipse([S*0.26, S*0.33, S*0.56, S*0.77], fill=(255, 255, 255, 255))
    d.ellipse([S*0.44, S*0.33, S*0.74, S*0.77], fill=(255, 255, 255, 255))
    d.rectangle([S*0.38, S*0.39, S*0.62, S*0.73], fill=(255, 255, 255, 255))
    # Bite cutout (blend with gradient color at right)
    d.ellipse([S*0.62, S*0.40, S*0.84, S*0.63], fill=(82, 114, 243, 255))
    # Leaf
    d.ellipse([S*0.48, S*0.17, S*0.61, S*0.31], fill=(255, 255, 255, 255))
    return img.resize((size, size), Image.Resampling.LANCZOS)

def make_icon_android(size=96):
    img, ss = draw_rounded_grad_box(size, (16, 185, 129, 255), (5, 150, 105, 255), 22, (110, 231, 183, 180))
    S = size * ss
    d = ImageDraw.Draw(img)
    # Android robot head dome
    d.pieslice([S*0.23, S*0.34, S*0.77, S*0.84], 180, 360, fill=(255, 255, 255, 255))
    d.rounded_rectangle([S*0.23, S*0.57, S*0.77, S*0.67], radius=S*0.04, fill=(255, 255, 255, 255))
    # Antennae
    d.line([(S*0.37, S*0.37), (S*0.30, S*0.24)], fill=(255, 255, 255, 255), width=ss*4)
    d.line([(S*0.63, S*0.37), (S*0.70, S*0.24)], fill=(255, 255, 255, 255), width=ss*4)
    # Eyes
    d.ellipse([S*0.37, S*0.46, S*0.44, S*0.53], fill=(10, 165, 115, 255))
    d.ellipse([S*0.56, S*0.46, S*0.63, S*0.53], fill=(10, 165, 115, 255))
    return img.resize((size, size), Image.Resampling.LANCZOS)

def make_icon_recovery(size=84):
    img, ss = draw_rounded_grad_box(size, (68, 42, 18, 230), (48, 28, 14, 230), 18, (245, 158, 11, 220))
    S = size * ss
    d = ImageDraw.Draw(img)
    col = (251, 191, 36, 255)
    # Minimal shield + check/wrench bar
    d.line([(S*0.30, S*0.70), (S*0.64, S*0.36)], fill=col, width=ss*6)
    d.arc([S*0.50, S*0.20, S*0.78, S*0.48], 40, 290, fill=col, width=ss*5)
    d.ellipse([S*0.24, S*0.62, S*0.38, S*0.76], outline=col, width=ss*4)
    return img.resize((size, size), Image.Resampling.LANCZOS)

def make_icon_fastboot(size=84):
    img, ss = draw_rounded_grad_box(size, (38, 36, 78, 230), (26, 24, 58, 230), 18, (129, 140, 248, 220))
    S = size * ss
    d = ImageDraw.Draw(img)
    col = (165, 180, 252, 255)
    # Terminal prompt >_
    d.line([(S*0.28, S*0.34), (S*0.46, S*0.50), (S*0.28, S*0.66)], fill=col, width=ss*6, joint="curve")
    d.line([(S*0.52, S*0.66), (S*0.74, S*0.66)], fill=col, width=ss*6)
    return img.resize((size, size), Image.Resampling.LANCZOS)

def make_icon_power(size=84):
    img, ss = draw_rounded_grad_box(size, (74, 24, 28, 230), (50, 16, 20, 230), 18, (248, 113, 113, 220))
    S = size * ss
    d = ImageDraw.Draw(img)
    col = (252, 165, 165, 255)
    # Power arc + vertical stem
    d.arc([S*0.26, S*0.28, S*0.74, S*0.76], 305, 235, fill=col, width=ss*6)
    d.line([(S*0.50, S*0.21), (S*0.50, S*0.49)], fill=col, width=ss*6)
    return img.resize((size, size), Image.Resampling.LANCZOS)

def write_c_array(f, name, data):
    f.write(f"static const UINT8 {name}[{len(data)}] = {{\n")
    for i in range(0, len(data), 20):
        f.write("  " + ",".join(str(b) for b in data[i:i+20]) + ",\n")
    f.write("};\n\n")

def main():
    fonts = [
        bake_font(FONT_BOLD, 88, "FontHero"),
        bake_font(FONT_BOLD, 56, "FontTitle"),
        bake_font(FONT_REG,  34, "FontSub"),
        bake_font(FONT_REG,  27, "FontSmall"),
    ]
    icons = [
        ("IconLogo",     make_logo_unixnu(156)),
        ("IconIos",      make_icon_ios(124)),
        ("IconAndroid",  make_icon_android(124)),
        ("IconRecovery", make_icon_recovery(108)),
        ("IconFastboot", make_icon_fastboot(108)),
        ("IconPower",    make_icon_power(108)),
    ]
    with OUT_HDR.open("w") as f:
        f.write("#pragma once\n#include <Uefi.h>\n\n")
        f.write("typedef struct { UINT8 W, H; INT8 XOff, YOff; UINT8 Adv; UINT32 Off; } UNIXNU_AA_GLYPH;\n")
        f.write("typedef struct { UINT16 Height, Ascent; const UNIXNU_AA_GLYPH *Glyphs; const UINT8 *Blobs; } UNIXNU_AA_FONT;\n")
        f.write("typedef struct { UINT16 W, H; const UINT8 *Rgba; } UNIXNU_RGBA_ICON;\n\n")
        for ft in fonts:
            write_c_array(f, f"m{ft['name']}Blobs", ft["blobs"])
            f.write(f"static const UNIXNU_AA_GLYPH m{ft['name']}Glyphs[95] = {{\n")
            for w, h, xo, yo, adv, off in ft["glyphs"]:
                f.write(f"  {{{w},{h},{xo},{yo},{adv},{off}}},\n")
            f.write("};\n")
            f.write(f"static const UNIXNU_AA_FONT m{ft['name']} = {{{ft['height']},{ft['ascent']},m{ft['name']}Glyphs,m{ft['name']}Blobs}};\n\n")
        for name, img in icons:
            w, h = img.size
            write_c_array(f, f"m{name}Rgba", img.tobytes())
            f.write(f"static const UNIXNU_RGBA_ICON m{name} = {{{w},{h},m{name}Rgba}};\n\n")
    print(f"Wrote {OUT_HDR} ({OUT_HDR.stat().st_size:,} bytes)")

if __name__ == "__main__":
    main()
