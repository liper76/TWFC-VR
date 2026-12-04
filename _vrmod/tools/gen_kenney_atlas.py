#!/usr/bin/env python3
"""
Generate _vrmod/src/vr_kenney_atlas.h from official CC0 1.0 Public Domain
Kenney Input Prompts PNGs (https://kenney.nl/assets/input-prompts).

Downloads 64x64 PNGs into a scratch cache folder (outside the repo), trims
excess transparent padding with a ~6% margin, centers into 64x64 RGBA, and
packs them losslessly with a simple zero-dependency RGBA RLE codec.
"""

import io
import os
import sys
import urllib.parse
import urllib.request
from PIL import Image

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT_HEADER = os.path.join(REPO_ROOT, "_vrmod", "src", "vr_kenney_atlas.h")
CACHE_DIR = os.path.join(
    os.path.expanduser("~"),
    ".gemini", "antigravity", "brain",
    "eb44a751-02db-413a-814d-91122f2f8b42",
    "scratch", "kenney_cache",
)
BASE_URL = "https://raw.githubusercontent.com/Maaack/Kenney-Input-Prompts/main/"

# (C++ enum name, relative path in Kenney-Input-Prompts)
GLYPHS = [
    # Meta Quest / Oculus Touch
    ("kKgQuestA", "Meta Quest/Default/quest_button_a.png"),
    ("kKgQuestB", "Meta Quest/Default/quest_button_b.png"),
    ("kKgQuestX", "Meta Quest/Default/quest_button_x.png"),
    ("kKgQuestY", "Meta Quest/Default/quest_button_y.png"),
    ("kKgQuestGripL", "Meta Quest/Default/quest_grip_left.png"),
    ("kKgQuestGripR", "Meta Quest/Default/quest_grip_right.png"),
    ("kKgQuestTrigL", "Meta Quest/Default/quest_trigger_left.png"),
    ("kKgQuestTrigR", "Meta Quest/Default/quest_trigger_right.png"),
    ("kKgQuestStickL", "Meta Quest/Default/quest_stick_l.png"),
    ("kKgQuestStickLPress", "Meta Quest/Default/quest_stick_l_press.png"),
    ("kKgQuestStickR", "Meta Quest/Default/quest_stick_r.png"),
    ("kKgQuestStickRPress", "Meta Quest/Default/quest_stick_r_press.png"),
    ("kKgQuestStickRVert", "Meta Quest/Default/quest_stick_r_vertical.png"),
    ("kKgQuestMenu", "Meta Quest/Default/quest_button_menu.png"),

    # Valve Index
    ("kKgIndexA", "Valve Index/Default/index_button_a.png"),
    ("kKgIndexB", "Valve Index/Default/index_button_b.png"),
    ("kKgIndexTrigL", "Valve Index/Default/index_lt.png"),
    ("kKgIndexTrigR", "Valve Index/Default/index_rt.png"),
    ("kKgIndexStickL", "Valve Index/Default/index_stick_l.png"),
    ("kKgIndexStickLPress", "Valve Index/Default/index_stick_l_press.png"),
    ("kKgIndexStickR", "Valve Index/Default/index_stick_r.png"),
    ("kKgIndexStickRPress", "Valve Index/Default/index_stick_r_press.png"),
    ("kKgIndexStickRVert", "Valve Index/Default/index_stick_r_vertical.png"),
    ("kKgIndexTrack", "Valve Index/Default/index_track.png"),
    ("kKgIndexTrackPress", "Valve Index/Default/index_track_press.png"),

    # PlayStation VR2 Sense
    ("kKgPsCross", "PlayStation Series/Default/playstation_button_color_cross.png"),
    ("kKgPsCircle", "PlayStation Series/Default/playstation_button_color_circle.png"),
    ("kKgPsSquare", "PlayStation Series/Default/playstation_button_color_square.png"),
    ("kKgPsTriangle", "PlayStation Series/Default/playstation_button_color_triangle.png"),
    ("kKgPsL1", "PlayStation Series/Default/playstation_trigger_l1.png"),
    ("kKgPsR1", "PlayStation Series/Default/playstation_trigger_r1.png"),
    ("kKgPsL2", "PlayStation Series/Default/playstation_trigger_l2.png"),
    ("kKgPsR2", "PlayStation Series/Default/playstation_trigger_r2.png"),
    ("kKgPsStickL", "PlayStation Series/Default/playstation_stick_l.png"),
    ("kKgPsStickLPress", "PlayStation Series/Default/playstation_stick_l_press.png"),
    ("kKgPsStickR", "PlayStation Series/Default/playstation_stick_r.png"),
    ("kKgPsStickRPress", "PlayStation Series/Default/playstation_stick_r_press.png"),
    ("kKgPsStickRVert", "PlayStation Series/Default/playstation_stick_r_vertical.png"),
    ("kKgPsOptions", "PlayStation Series/Default/playstation5_button_options.png"),
    ("kKgPsCreate", "PlayStation Series/Default/playstation5_button_create.png"),

    # Pico / Steam Frame / Generic Dual-VR
    ("kKgFrameA", "Steam Frame/Default/frame_button_a.png"),
    ("kKgFrameB", "Steam Frame/Default/frame_button_b.png"),
    ("kKgFrameX", "Steam Frame/Default/frame_button_x.png"),
    ("kKgFrameY", "Steam Frame/Default/frame_button_y.png"),
    ("kKgFrameGripL", "Steam Frame/Default/frame_lg.png"),
    ("kKgFrameGripR", "Steam Frame/Default/frame_rg.png"),
    ("kKgFrameTrigL", "Steam Frame/Default/frame_button_l2.png"),
    ("kKgFrameTrigR", "Steam Frame/Default/frame_button_r2.png"),
    ("kKgFrameStickL", "Steam Frame/Default/frame_stick_l.png"),
    ("kKgFrameStickLPress", "Steam Frame/Default/frame_stick_l_press.png"),
    ("kKgFrameStickR", "Steam Frame/Default/frame_stick_r.png"),
    ("kKgFrameStickRPress", "Steam Frame/Default/frame_stick_r_press.png"),
    ("kKgFrameStickRVert", "Steam Frame/Default/frame_stick_r_vertical.png"),
    ("kKgFrameMenu", "Steam Frame/Default/frame_button_options.png"),
    ("kKgFrameView", "Steam Frame/Default/frame_button_view.png"),

    # Physical VR gesture icons (Touch/Default & Flairs/Default - universal across headsets)
    ("kKgGestureSwing", "@compose:swing"),
    ("kKgGestureSpread", "@compose:spread"),
    ("kKgGestureWrist", "Touch/Default/touch_rotate_right.png"),
    ("kKgGestureHandAim", "Touch/Default/touch_swipe_move.png"),
    ("kKgGestureLook", "Flairs/Default/flair_circle_target_a.png"),
]


def fetch_png(rel_path: str) -> bytes:
    cache_path = os.path.join(CACHE_DIR, rel_path.replace("/", os.sep))
    if os.path.isfile(cache_path) and os.path.getsize(cache_path) > 0:
        with open(cache_path, "rb") as f:
            return f.read()
    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    url = BASE_URL + "/".join(urllib.parse.quote(p) for p in rel_path.split("/"))
    req = urllib.request.Request(url, headers={"User-Agent": "twfc-vr-atlas-gen"})
    with urllib.request.urlopen(req, timeout=20) as resp:
        data = resp.read()
    if len(data) < 64:
        raise RuntimeError(f"Downloaded PNG too small for {rel_path}: {len(data)} bytes")
    with open(cache_path, "wb") as f:
        f.write(data)
    return data


def img_pixels(im: Image.Image) -> list[tuple[int, int, int, int]]:
    if hasattr(im, "get_flattened_data"):
        return list(im.get_flattened_data())
    return list(im.getdata())


def normalize_64(png_bytes: bytes) -> list[tuple[int, int, int, int]]:
    im = Image.open(io.BytesIO(png_bytes)).convert("RGBA")
    bbox = im.getbbox()
    if not bbox:
        raise RuntimeError("Blank PNG encountered")
    cropped = im.crop(bbox)
    cw, ch = cropped.size
    # ~6% margin -> target max dimension = 56 inside 64x64
    target = 56
    scale = min(target / cw, target / ch)
    nw = max(1, int(round(cw * scale)))
    nh = max(1, int(round(ch * scale)))
    resized = cropped.resize((nw, nh), Image.Resampling.BICUBIC)
    canvas = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    ox = (64 - nw) // 2
    oy = (64 - nh) // 2
    canvas.paste(resized, (ox, oy))
    return img_pixels(canvas)


def compose_gesture(kind: str) -> list[tuple[int, int, int, int]]:
    def open_rgba(rel: str) -> Image.Image:
        return Image.open(io.BytesIO(fetch_png(rel))).convert("RGBA")

    canvas = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
    if kind == "swing":
        arc = open_rgba("Flairs/Default/flair_arrow_backforth.png")
        fist = open_rgba("Touch/Default/touch_hand_closed.png")
        arc = arc.crop(arc.getbbox()).resize((50, 26), Image.Resampling.BICUBIC)
        fist = fist.crop(fist.getbbox()).resize((34, 30), Image.Resampling.BICUBIC)
        canvas.alpha_composite(arc, ((64 - arc.width) // 2, 5))
        canvas.alpha_composite(fist, ((64 - fist.width) // 2, 31))
    elif kind == "spread":
        hand = open_rgba("Touch/Default/touch_hand_open.png")
        hc = hand.crop(hand.getbbox())
        s = 28 / max(hc.width, hc.height)
        hr = hc.resize((max(1, int(round(hc.width * s))), max(1, int(round(hc.height * s)))), Image.Resampling.BICUBIC)
        hl = hr.transpose(Image.Transpose.FLIP_LEFT_RIGHT)
        arr = open_rgba("Flairs/Default/flair_arrows_horizontal.png")
        ac = arr.crop(arr.getbbox())
        ar = ac.resize((58, max(1, int(round(ac.height * (58 / ac.width))))), Image.Resampling.BICUBIC)
        canvas.alpha_composite(ar, (3, 10))
        canvas.alpha_composite(hl, (5, 32))
        canvas.alpha_composite(hr, (64 - 5 - hr.width, 32))
    else:
        raise RuntimeError(f"Unknown composite gesture: {kind}")
    return img_pixels(canvas)


def rle_encode(pixels: list[tuple[int, int, int, int]]) -> bytes:
    """
    Simple lossless RGBA RLE:
      tag >= 0x80: repeat next 4 bytes (R,G,B,A) (tag - 0x80 + 1) times [1..128]
      tag <  0x80: copy (tag + 1) literal RGBA pixels [1..128]
    """
    out = bytearray()
    n = len(pixels)
    i = 0
    while i < n:
        # Check for run of identical pixels
        run = 1
        while i + run < n and run < 128 and pixels[i + run] == pixels[i]:
            run += 1
        if run >= 2:
            out.append(0x80 | (run - 1))
            r, g, b, a = pixels[i]
            out.extend((r, g, b, a))
            i += run
        else:
            lit_start = i
            lit = 0
            while i < n and lit < 128:
                if i + 1 < n and pixels[i] == pixels[i + 1]:
                    break
                i += 1
                lit += 1
            out.append(lit - 1)
            for p in pixels[lit_start:lit_start + lit]:
                out.extend(p)
    return bytes(out)


def main() -> int:
    blob = bytearray()
    entries = []
    for name, rel in GLYPHS:
        try:
            if rel.startswith("@compose:"):
                px = compose_gesture(rel.split(":", 1)[1])
            else:
                raw = fetch_png(rel)
                px = normalize_64(raw)
            enc = rle_encode(px)
        except Exception as e:
            print(f"ERROR fetching/packing {name} ({rel}): {e}", file=sys.stderr)
            return 1
        entries.append((name, len(blob), len(enc), rel))
        blob.extend(enc)

    lines = []
    lines.append("#pragma once")
    lines.append("// Auto-generated by _vrmod/tools/gen_kenney_atlas.py")
    lines.append("// Source: Kenney Input Prompts (https://kenney.nl/assets/input-prompts) - CC0 1.0 Public Domain")
    lines.append("#include <stdint.h>")
    lines.append("#include <string.h>")
    lines.append("#include <math.h>")
    lines.append("")
    lines.append("enum KenneyGlyphId {")
    lines.append("    kKgNone = -1,")
    for idx, (name, _, _, rel) in enumerate(entries):
        lines.append(f"    {name} = {idx}, // {rel}")
    lines.append(f"    kKgCount = {len(entries)}")
    lines.append("};")
    lines.append("")
    lines.append("namespace kenney {")
    lines.append("")
    lines.append("static constexpr int kGlyphSize = 64;")
    lines.append("")
    lines.append("struct GlyphEntry { uint32_t offset; uint32_t length; };")
    lines.append("")
    lines.append(f"static const GlyphEntry kEntries[{len(entries)}] = {{")
    for name, off, length, _ in entries:
        lines.append(f"    {{ {off}u, {length}u }}, // {name}")
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint8_t kAtlasData[{len(blob)}] = {{")
    for i in range(0, len(blob), 20):
        chunk = ", ".join(f"0x{b:02X}" for b in blob[i:i + 20])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("// Decodes a 64x64 glyph into straight RGBA (R | G<<8 | B<<16 | A<<24).")
    lines.append("inline bool DecodeKenneyGlyph(KenneyGlyphId id, uint32_t outRgba[64 * 64]) {")
    lines.append("    if ((int)id < 0 || (int)id >= (int)kKgCount || !outRgba) return false;")
    lines.append("    const GlyphEntry& e = kEntries[(int)id];")
    lines.append("    const uint8_t* p = kAtlasData + e.offset;")
    lines.append("    const uint8_t* end = p + e.length;")
    lines.append("    int dst = 0;")
    lines.append("    while (p < end && dst < 4096) {")
    lines.append("        uint8_t tag = *p++;")
    lines.append("        if (tag & 0x80) {")
    lines.append("            int cnt = (tag & 0x7F) + 1;")
    lines.append("            if (p + 4 > end) break;")
    lines.append("            uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);")
    lines.append("            p += 4;")
    lines.append("            for (int k = 0; k < cnt && dst < 4096; k++) outRgba[dst++] = px;")
    lines.append("        } else {")
    lines.append("            int cnt = (tag & 0x7F) + 1;")
    lines.append("            for (int k = 0; k < cnt && dst < 4096 && p + 4 <= end; k++) {")
    lines.append("                outRgba[dst++] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);")
    lines.append("                p += 4;")
    lines.append("            }")
    lines.append("        }")
    lines.append("    }")
    lines.append("    while (dst < 4096) outRgba[dst++] = 0;")
    lines.append("    return true;")
    lines.append("}")
    lines.append("")
    lines.append("// Premultiplied-alpha bilinear sample of a 64x64 straight-RGBA glyph (avoids dark fringes).")
    lines.append("inline void SampleKenneyBilinear(const uint32_t src[64 * 64], float u, float v,")
    lines.append("                                 float& outR, float& outG, float& outB, float& outA) {")
    lines.append("    if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) { outR = outG = outB = outA = 0.0f; return; }")
    lines.append("    float fx = u * 63.0f;")
    lines.append("    float fy = v * 63.0f;")
    lines.append("    int x0 = (int)floorf(fx); int y0 = (int)floorf(fy);")
    lines.append("    int x1 = x0 + 1; int y1 = y0 + 1;")
    lines.append("    if (x0 < 0) x0 = 0; if (x0 > 63) x0 = 63;")
    lines.append("    if (x1 < 0) x1 = 0; if (x1 > 63) x1 = 63;")
    lines.append("    if (y0 < 0) y0 = 0; if (y0 > 63) y0 = 63;")
    lines.append("    if (y1 < 0) y1 = 0; if (y1 > 63) y1 = 63;")
    lines.append("    float tx = fx - (float)x0; float ty = fy - (float)y0;")
    lines.append("    auto fetch = [&](int x, int y, float& pr, float& pg, float& pb, float& pa) {")
    lines.append("        uint32_t c = src[(size_t)y * 64 + x];")
    lines.append("        pa = (float)((c >> 24) & 0xFF) * (1.0f / 255.0f);")
    lines.append("        pr = (float)(c & 0xFF) * (1.0f / 255.0f) * pa;")
    lines.append("        pg = (float)((c >> 8) & 0xFF) * (1.0f / 255.0f) * pa;")
    lines.append("        pb = (float)((c >> 16) & 0xFF) * (1.0f / 255.0f) * pa;")
    lines.append("    };")
    lines.append("    float r00, g00, b00, a00, r10, g10, b10, a10, r01, g01, b01, a01, r11, g11, b11, a11;")
    lines.append("    fetch(x0, y0, r00, g00, b00, a00);")
    lines.append("    fetch(x1, y0, r10, g10, b10, a10);")
    lines.append("    fetch(x0, y1, r01, g01, b01, a01);")
    lines.append("    fetch(x1, y1, r11, g11, b11, a11);")
    lines.append("    float w00 = (1.0f - tx) * (1.0f - ty);")
    lines.append("    float w10 = tx * (1.0f - ty);")
    lines.append("    float w01 = (1.0f - tx) * ty;")
    lines.append("    float w11 = tx * ty;")
    lines.append("    float pr = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;")
    lines.append("    float pg = g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11;")
    lines.append("    float pb = b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11;")
    lines.append("    float pa = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;")
    lines.append("    outA = pa;")
    lines.append("    if (pa > 0.001f) {")
    lines.append("        float inv = 1.0f / pa;")
    lines.append("        outR = pr * inv; outG = pg * inv; outB = pb * inv;")
    lines.append("        if (outR > 1.0f) outR = 1.0f;")
    lines.append("        if (outG > 1.0f) outG = 1.0f;")
    lines.append("        if (outB > 1.0f) outB = 1.0f;")
    lines.append("    } else {")
    lines.append("        outR = outG = outB = 0.0f;")
    lines.append("    }")
    lines.append("}")
    lines.append("")
    lines.append("} // namespace kenney")
    lines.append("")

    with open(OUT_HEADER, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))

    print(f"Generated {OUT_HEADER}: {len(entries)} glyphs, {len(blob)} bytes RLE ({len(blob)/1024:.1f} KB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
