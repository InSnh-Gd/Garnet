#!/usr/bin/env python3
"""
GarnetRX 1280x640 GitHub Social Preview Generator (Datasheet Monolith).

Edit COPY_CONFIG below to adjust repository text, lead description, or the
4-column hardware specification strip, then run:
    python3 docs/assets/brand/generate_social_preview.py
"""
from pathlib import Path
import os
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

COPY_CONFIG = {
    "owner_prefix": "InSnh-Gd /",
    "wordmark_primary": "Garnet",
    "wordmark_suffix": "RX",
    "top_right_tag": "OPEN-SOURCE · MACOS 26",
    "lead_line": "Hardware-accelerated AMD RDNA 4 graphics, compute & display.",
    "sub_line": "GFX12 MES scheduling, Full-BAR VRAM, Vulkan 1.4, MetalFX & zero-copy 4K media.",
    "columns": [
        # (Header Label, Value Text, Highlight Header in Garnet Red?)
        ("SILICON",        "Navi 44 & Navi 48",       False),
        ("GRAPHICS & AI",  "Metal 3/4 · MLX WMMA",    False),
        ("DISPLAY ENGINE", "DCN 4.01 · DP 2.1 & FRL", False),
        ("MEDIA & KERNEL", "VCN 5.0 · BootKC / AuxKC", True),
    ],
}

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[2]
GEM_PATH = HERE / "garnetrx-mark-dark-512.png"
OUT_PATHS = [HERE / "garnetrx-social-preview.png"]
if (REPO_ROOT / "site").is_dir():
    OUT_PATHS.append(REPO_ROOT / "site" / "assets" / "social-preview.png")


def _fc_match(pattern: str) -> str | None:
    try:
        out = subprocess.check_output(
            ["fc-match", "-f", "%{file}", pattern],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        return out if out and os.path.exists(out) else None
    except (OSError, subprocess.CalledProcessError):
        return None


def load_font(candidates: list[str], fc_patterns: list[str], size: int, weight: int | None = None):
    font_path = None
    for p in candidates:
        if os.path.exists(p):
            font_path = p
            break
    if font_path is None:
        for pat in fc_patterns:
            matched = _fc_match(pat)
            if matched:
                font_path = matched
                break
    if font_path is None:
        raise FileNotFoundError(
            f"Could not locate font. Install Inter and JetBrains Mono / Cascadia Mono. Checked: {candidates}"
        )
    font = ImageFont.truetype(font_path, size)
    if weight is not None:
        try:
            axes = font.get_variation_axes()
            if any(ax.get("name") == b"Weight" or ax.get("tag") == "wght" for ax in axes):
                vals = [
                    weight if (ax.get("name") == b"Weight" or ax.get("tag") == "wght") else ax["default"]
                    for ax in axes
                ]
                font.set_variation_by_axes(vals)
        except (OSError, ValueError, AttributeError):
            pass
    return font


def build() -> None:
    S = 2
    W, H = 1280 * S, 640 * S
    img = Image.new("RGBA", (W, H), (8, 9, 12, 255))

    # Restrained ambient almandine glow behind the crystal mark
    yy, xx = np.ogrid[:H, :W]
    dist = np.sqrt((xx - 146 * S) ** 2 + (yy - 172 * S) ** 2)
    t = np.clip(1.0 - dist / (340 * S), 0.0, 1.0) ** 2.3
    overlay = Image.new("RGBA", (W, H), (168, 22, 48, 0))
    overlay.putalpha(Image.fromarray((t * 0.21 * 255).astype(np.uint8), mode="L"))
    img = Image.alpha_composite(img, overlay)
    draw = ImageDraw.Draw(img)

    # 1px architectural frame with subtle crimson top specular highlight
    bx0, by0, bx1, by1 = 50 * S, 46 * S, (1280 - 50) * S, (640 - 46) * S
    draw.rectangle([bx0, by0, bx1, by1], outline=(30, 34, 44, 255), width=S)
    draw.line([(84 * S, by0), (260 * S, by0)], fill=(176, 34, 60, 255), width=S)

    # Dark-surface crystal mark
    gem = Image.open(GEM_PATH).convert("RGBA")
    gem = gem.crop(gem.getbbox())
    gw, gh = gem.size
    target_h = 124 * S
    target_w = int(round(gw * (target_h / gh)))
    gem_rs = gem.resize((target_w, target_h), Image.Resampling.LANCZOS)
    img.alpha_composite(
        gem_rs,
        (int(round(144 * S - target_w / 2)), int(round(172 * S - target_h / 2))),
    )
    draw = ImageDraw.Draw(img)

    # Fonts
    f_owner = load_font(
        ["/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"],
        ["JetBrains Mono:style=Regular", "Cascadia Mono:style=Regular", "DejaVu Sans Mono:style=Book"],
        19 * S,
    )
    f_tag = load_font(
        ["/usr/share/fonts/TTF/JetBrainsMono-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"],
        ["JetBrains Mono:style=Bold", "Cascadia Mono:style=Bold", "DejaVu Sans Mono:style=Bold"],
        15 * S,
    )
    f_g = load_font(
        ["/usr/share/fonts/opentype/inter/InterDisplay-SemiBold.otf", "/Library/Fonts/SF-Pro-Display-Semibold.otf"],
        ["Inter:style=SemiBold", "Noto Sans:style=SemiBold", "DejaVu Sans:style=Bold"],
        82 * S,
        weight=600,
    )
    f_r = load_font(
        ["/usr/share/fonts/opentype/inter/InterDisplay-Light.otf", "/Library/Fonts/SF-Pro-Display-Light.otf"],
        ["Inter:style=Light", "Noto Sans:style=Light", "DejaVu Sans:style=Book"],
        82 * S,
        weight=300,
    )
    f_lead = load_font(
        ["/usr/share/fonts/opentype/inter/InterDisplay-Medium.otf", "/Library/Fonts/SF-Pro-Display-Medium.otf"],
        ["Inter:style=Medium", "Noto Sans:style=Medium", "DejaVu Sans:style=Bold"],
        31 * S,
        weight=500,
    )
    f_sub = load_font(
        ["/usr/share/fonts/opentype/inter/Inter-Regular.otf", "/Library/Fonts/SF-Pro-Text-Regular.otf"],
        ["Inter:style=Regular", "Noto Sans:style=Regular", "DejaVu Sans:style=Book"],
        20 * S,
        weight=400,
    )
    f_ck = load_font(
        ["/usr/share/fonts/TTF/JetBrainsMono-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"],
        ["JetBrains Mono:style=Bold", "Cascadia Mono:style=Bold", "DejaVu Sans Mono:style=Bold"],
        14 * S,
    )
    f_cv = load_font(
        ["/usr/share/fonts/opentype/inter/Inter-Medium.otf", "/Library/Fonts/SF-Pro-Text-Medium.otf"],
        ["Inter:style=Medium", "Noto Sans:style=Medium", "DejaVu Sans:style=Bold"],
        18 * S,
        weight=500,
    )

    # Header Lockup
    tx = 218 * S
    draw.text((tx, 140 * S), COPY_CONFIG["owner_prefix"], font=f_owner, fill=(134, 142, 158, 255), anchor="ls")
    draw.text((1184 * S, 140 * S), COPY_CONFIG["top_right_tag"], font=f_tag, fill=(224, 72, 98, 255), anchor="rs")

    draw.text((tx, 222 * S), COPY_CONFIG["wordmark_primary"], font=f_g, fill=(245, 246, 248, 255), anchor="ls")
    w_primary = draw.textlength(COPY_CONFIG["wordmark_primary"], font=f_g)
    draw.text((tx + w_primary + 2 * S, 222 * S), COPY_CONFIG["wordmark_suffix"], font=f_r, fill=(154, 163, 178, 255), anchor="ls")

    # Positioning copy
    lx, rx = 96 * S, 1184 * S
    draw.text((lx, 314 * S), COPY_CONFIG["lead_line"], font=f_lead, fill=(230, 234, 242, 255), anchor="ls")
    draw.text((lx, 356 * S), COPY_CONFIG["sub_line"], font=f_sub, fill=(142, 150, 166, 255), anchor="ls")

    # Bottom 4-column frameless datasheet strip (y < 510 clears X/Twitter bottom-left badge)
    draw.line([(lx, 414 * S), (rx, 414 * S)], fill=(30, 34, 44, 255), width=S)
    cols = COPY_CONFIG["columns"]
    col_w = (rx - lx) // len(cols)

    for i, (k, v, accent) in enumerate(cols):
        cx = lx + i * col_w
        if i > 0:
            draw.line([(cx, 434 * S), (cx, 502 * S)], fill=(28, 32, 42, 255), width=S)
            cx += 20 * S
        kc = (224, 72, 98, 255) if accent else (122, 130, 146, 255)
        draw.text((cx, 452 * S), k, font=f_ck, fill=kc, anchor="ls")
        draw.text((cx, 488 * S), v, font=f_cv, fill=(234, 237, 244, 255), anchor="ls")

    final = img.convert("RGB").resize((1280, 640), Image.Resampling.LANCZOS)
    for out_path in OUT_PATHS:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        final.save(out_path, "PNG", optimize=True)
        print(f"Generated {out_path} ({out_path.stat().st_size} bytes)")


if __name__ == "__main__":
    build()
