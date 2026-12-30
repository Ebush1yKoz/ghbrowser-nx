import io
import math
import os
from PIL import Image, ImageDraw, ImageFilter

S = 1024  # 4x supersampling canvas


def lerp(a, b, t):
    return a + (b - a) * t


def lerp_col(c1, c2, t):
    return tuple(int(round(lerp(a, b, t))) for a, b in zip(c1, c2))


def cubic_bezier(p0, p1, p2, p3, steps=200):
    pts = []
    for i in range(steps + 1):
        t = i / steps
        u = 1.0 - t
        x = (u**3) * p0[0] + 3 * (u**2) * t * p1[0] + 3 * u * (t**2) * p2[0] + (t**3) * p3[0]
        y = (u**3) * p0[1] + 3 * (u**2) * t * p1[1] + 3 * u * (t**2) * p2[1] + (t**3) * p3[1]
        pts.append((x, y))
    return pts


def draw_smooth_ribbon(draw, pts, half_w, fill_fn):
    """Draw a smooth constant-width ribbon by stamping overlapping quads + discs."""
    n = len(pts)
    for i in range(n - 1):
        t = i / max(1, n - 2)
        col = fill_fn(t)
        x0, y0 = pts[i]
        x1, y1 = pts[i + 1]
        dx, dy = x1 - x0, y1 - y0
        ln = math.hypot(dx, dy)
        if ln < 1e-6:
            continue
        nx, ny = -dy / ln * half_w, dx / ln * half_w
        poly = [
            (x0 + nx, y0 + ny),
            (x0 - nx, y0 - ny),
            (x1 - nx, y1 - ny),
            (x1 + nx, y1 + ny),
        ]
        draw.polygon(poly, fill=col)
        draw.ellipse((x0 - half_w, y0 - half_w, x0 + half_w, y0 + half_w), fill=col)
    x_end, y_end = pts[-1]
    col_end = fill_fn(1.0)
    draw.ellipse((x_end - half_w, y_end - half_w, x_end + half_w, y_end + half_w), fill=col_end)


def vertical_gradient(w, h, top_col, bot_col):
    img = Image.new("RGBA", (w, h))
    dr = ImageDraw.Draw(img)
    for y in range(h):
        t = y / max(1, h - 1)
        dr.line([(0, y), (w, y)], fill=lerp_col(top_col, bot_col, t) + (255,))
    return img


def make_radial_glow(size, color_rgba, radius):
    layer = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    dr = ImageDraw.Draw(layer)
    cx, cy = size // 2, size // 2
    dr.ellipse((cx - radius, cy - radius, cx + radius, cy + radius), fill=color_rgba)
    return layer.filter(ImageFilter.GaussianBlur(radius=radius * 0.65))


def draw_icon():
    # 1. Background gradient
    bg = vertical_gradient(S, S, (12, 18, 29), (20, 30, 46))

    # Subtle ambient glow behind left (cyan) and right (coral-red) controllers
    glow_l = make_radial_glow(S, (0, 215, 235, 62), 250)
    glow_r = make_radial_glow(S, (255, 75, 85, 58), 250)
    bg.alpha_composite(glow_l, (-220, 10))
    bg.alpha_composite(glow_r, (220, 10))

    # Soft vignette corners for depth
    vig = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    vdr = ImageDraw.Draw(vig)
    vdr.rounded_rectangle((-180, -180, S + 180, S + 180), radius=420, outline=(4, 7, 13, 140), width=260)
    vig = vig.filter(ImageFilter.GaussianBlur(90))
    bg.alpha_composite(vig)

    # 2. Drop shadow beneath Switch silhouette
    shadow = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    sdr = ImageDraw.Draw(shadow)
    # Left Joy-Con shadow
    sdr.rounded_rectangle((74, 182, 310, 874), radius=128, fill=(0, 0, 0, 155))
    # Right Joy-Con shadow
    sdr.rounded_rectangle((714, 182, 950, 874), radius=128, fill=(0, 0, 0, 155))
    # Center body shadow
    sdr.rounded_rectangle((246, 134, 778, 922), radius=76, fill=(0, 0, 0, 180))
    shadow = shadow.filter(ImageFilter.GaussianBlur(34))
    bg.alpha_composite(shadow)

    # 3. Left Joy-Con (Neon Cyan gradient)
    ljc_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(ljc_mask).rounded_rectangle((68, 166, 326, 858), radius=126, fill=255)
    ljc_grad = vertical_gradient(S, S, (34, 232, 248), (0, 162, 198))
    # Inner subtle glossy edge
    ljc_hl = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(ljc_hl).rounded_rectangle((76, 174, 318, 850), radius=120, outline=(190, 252, 255, 110), width=6)
    ljc_grad.alpha_composite(ljc_hl)
    bg.paste(ljc_grad, (0, 0), ljc_mask)

    # Left Joy-Con stick & minus button
    jdr = ImageDraw.Draw(bg)
    # Stick outer rim + inner cap
    scx_l, scy_l = 166, 378
    jdr.ellipse((scx_l - 48, scy_l - 48, scx_l + 48, scy_l + 48), fill=(8, 48, 62))
    jdr.ellipse((scx_l - 38, scy_l - 38, scx_l + 38, scy_l + 38), fill=(18, 30, 42))
    jdr.ellipse((scx_l - 38, scy_l - 38, scx_l + 38, scy_l + 38), outline=(52, 82, 102), width=4)
    # Minus button
    jdr.rounded_rectangle((146, 658, 194, 676), radius=8, fill=(10, 56, 70))

    # 4. Right Joy-Con (Neon Coral-Red gradient)
    rjc_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(rjc_mask).rounded_rectangle((698, 166, 956, 858), radius=126, fill=255)
    rjc_grad = vertical_gradient(S, S, (255, 98, 108), (222, 46, 62))
    rjc_hl = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(rjc_hl).rounded_rectangle((706, 174, 948, 850), radius=120, outline=(255, 210, 214, 110), width=6)
    rjc_grad.alpha_composite(rjc_hl)
    bg.paste(rjc_grad, (0, 0), rjc_mask)

    # Right Joy-Con plus button & stick
    jdr = ImageDraw.Draw(bg)
    pcx, pcy = 856, 360
    jdr.rounded_rectangle((pcx - 24, pcy - 9, pcx + 24, pcy + 9), radius=8, fill=(92, 14, 24))
    jdr.rounded_rectangle((pcx - 9, pcy - 24, pcx + 9, pcy + 24), radius=8, fill=(92, 14, 24))
    scx_r, scy_r = 858, 652
    jdr.ellipse((scx_r - 48, scy_r - 48, scx_r + 48, scy_r + 48), fill=(92, 14, 24))
    jdr.ellipse((scx_r - 38, scy_r - 38, scx_r + 38, scy_r + 38), fill=(36, 14, 20))
    jdr.ellipse((scx_r - 38, scy_r - 38, scx_r + 38, scy_r + 38), outline=(120, 44, 52), width=4)

    # 5. Center Console Glass Screen
    scr_box = (242, 114, 782, 910)
    scr_mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(scr_mask).rounded_rectangle(scr_box, radius=74, fill=255)
    scr_grad = vertical_gradient(S, S, (14, 21, 34), (10, 15, 24))

    # Diagonal soft glass reflection across upper-left
    sheen = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    ImageDraw.Draw(sheen).polygon(
        [(220, 90), (660, 90), (220, 620)],
        fill=(255, 255, 255, 22),
    )
    scr_grad.alpha_composite(sheen)
    bg.paste(scr_grad, (0, 0), scr_mask)

    # Crisp metallic bezel outline
    bezel = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    bdr = ImageDraw.Draw(bezel)
    bdr.rounded_rectangle(scr_box, radius=74, outline=(74, 96, 130, 235), width=12)
    bdr.rounded_rectangle((250, 122, 774, 902), radius=66, outline=(18, 28, 44, 255), width=6)
    bg.alpha_composite(bezel)

    # 6. Center Emblem: Git Branch merging into Download Arrow + Tray
    emblem = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    edr = ImageDraw.Draw(emblem)

    left_node = (398, 294)
    right_node = (626, 294)
    merge_pt = (512, 540)
    shaft_bottom = (512, 682)

    # Smooth curved stems (zero gaps, zero jagged artifacts!)
    left_curve = cubic_bezier(
        (left_node[0], left_node[1] + 48),
        (left_node[0], 455),
        (merge_pt[0], 425),
        merge_pt,
        steps=220,
    )
    right_curve = cubic_bezier(
        (right_node[0], right_node[1] + 48),
        (right_node[0], 455),
        (merge_pt[0], 425),
        merge_pt,
        steps=220,
    )

    white = (242, 248, 255, 255)
    cyan = (36, 224, 250, 255)
    cyan_deep = (18, 200, 245, 255)
    hw = 23

    # Right branch stem (cyan)
    draw_smooth_ribbon(edr, right_curve, hw, lambda t: lerp_col((58, 236, 255), (28, 212, 248), t) + (255,))
    # Left branch stem (pure white fading smoothly into cyan at merge)
    draw_smooth_ribbon(edr, left_curve, hw, lambda t: lerp_col((245, 249, 255), (36, 222, 250), max(0.0, (t - 0.35) / 0.65)) + (255,))

    # Central vertical shaft down into arrow
    edr.rounded_rectangle((512 - hw, 520, 512 + hw, shaft_bottom[1] + 6), radius=hw, fill=cyan)

    # Crisp arrow chevron V
    chevl = cubic_bezier((404, 588), (450, 634), (484, 668), (512, 696), steps=80)
    chevr = cubic_bezier((620, 588), (574, 634), (540, 668), (512, 696), steps=80)
    draw_smooth_ribbon(edr, chevl, 22, lambda t: cyan)
    draw_smooth_ribbon(edr, chevr, 22, lambda t: cyan)

    # Bottom rounded download tray
    tray_y = 774
    tray_hw = 21
    # Tray left wall
    draw_smooth_ribbon(edr, [(334, 704), (334, tray_y)], tray_hw, lambda t: cyan_deep)
    # Tray right wall
    draw_smooth_ribbon(edr, [(690, 704), (690, tray_y)], tray_hw, lambda t: cyan_deep)
    # Tray bottom bar
    draw_smooth_ribbon(edr, [(334, tray_y), (690, tray_y)], tray_hw, lambda t: cyan_deep)

    # Branch nodes (hollow crisp rings)
    r_out, r_in = 66, 31
    # Left node (bright white)
    edr.ellipse((left_node[0] - r_out, left_node[1] - r_out, left_node[0] + r_out, left_node[1] + r_out), fill=white)
    edr.ellipse((left_node[0] - r_in, left_node[1] - r_in, left_node[0] + r_in, left_node[1] + r_in), fill=(13, 19, 31, 255))

    # Right node (neon cyan)
    edr.ellipse((right_node[0] - r_out, right_node[1] - r_out, right_node[0] + r_out, right_node[1] + r_out), fill=cyan)
    edr.ellipse((right_node[0] - r_in, right_node[1] - r_in, right_node[0] + r_in, right_node[1] + r_in), fill=(13, 19, 31, 255))

    # Soft luminous neon glow behind emblem
    glow_layer = emblem.copy()
    glow_rgb = Image.new("RGBA", (S, S), (0, 220, 255, 0))
    glow_alpha = glow_layer.split()[3]
    glow_rgb.putalpha(glow_alpha)
    glow_blur = glow_rgb.filter(ImageFilter.GaussianBlur(28))
    glow_blur2 = glow_rgb.filter(ImageFilter.GaussianBlur(10))

    bg.alpha_composite(glow_blur)
    bg.alpha_composite(glow_blur2)
    bg.alpha_composite(emblem)

    return bg


def fmt_c_array(name, data):
    lines = [f"static const unsigned char {name}[] = {{"]
    for i in range(0, len(data), 20):
        chunk = ",".join(str(b) for b in data[i : i + 20])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(f"static const unsigned int {name}_len = {len(data)};")
    return "\n".join(lines)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    img_hr = draw_icon()

    # Save crisp 256x256 Baseline 4:2:0 JFIF icon.jpg (strict Nintendo Switch NRO/NSP standard)
    icon_256 = img_hr.resize((256, 256), Image.Resampling.LANCZOS).convert("RGB")
    icon_256.save(os.path.join(root, "icon.jpg"), format="JPEG", quality=92, subsampling=2, progressive=False)

    # Save preview PNG
    icon_256.save(os.path.join(root, "tools", "icon_preview.png"), format="PNG")

    # Export embedded PNGs for main header (40x40) and Settings page (128x128)
    icon_40 = img_hr.resize((40, 40), Image.Resampling.LANCZOS)
    b40 = io.BytesIO()
    icon_40.save(b40, format="PNG", optimize=True)

    icon_128 = img_hr.resize((128, 128), Image.Resampling.LANCZOS)
    b128 = io.BytesIO()
    icon_128.save(b128, format="PNG", optimize=True)

    hdr_path = os.path.join(root, "include", "app_icon_data.h")
    with open(hdr_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// Auto-generated by tools/make_icon.py - do not edit\n#pragma once\n\n")
        f.write(fmt_c_array("APP_ICON_SMALL_PNG", b40.getvalue()))
        f.write("\n\n")
        f.write(fmt_c_array("APP_ICON_LARGE_PNG", b128.getvalue()))
        f.write("\n")

    print(f"Generated icon.jpg (256x256), small ({len(b40.getvalue())} B), large ({len(b128.getvalue())} B)")


if __name__ == "__main__":
    main()
