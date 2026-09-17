#!/usr/bin/env python3
"""Quest 3S 仮想モニタの可読性比較用テスト画像を生成する。

サブコマンド:
  patterns  1280x800 の合成パターン (P1/P2/P3 と _ssaa 版) を出力する
  compare   撮影したスクリーンショットから比較セット (A/B/C/D) を生成する
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

TOOLS_DIR = Path(__file__).resolve().parent
DEFAULT_OUT_DIR = TOOLS_DIR / "out"
FONTS_DIR = Path(r"C:\Windows\Fonts")

NATIVE_SIZE = (1280, 800)
HIDPI_SIZE = (2560, 1600)
FHD_SIZE = (1920, 1080)
FHD_OUT_SIZE = (1280, 720)

# (ファイル名, ファミリー名に含まれるべき文字列)。ttc は該当する face を探す。
MONO_FONT_CANDIDATES = [
    ("CascadiaMono.ttf", "Cascadia Mono"),
    ("consola.ttf", "Consolas"),
]
JP_FONT_CANDIDATES = [
    ("BIZ-UDGothicR.ttc", "BIZ UDGothic"),
    ("YuGothR.ttc", "Yu Gothic UI"),
    ("meiryo.ttc", "Meiryo"),
]

MONO_SAMPLE = 'fn main() { let v = vec![1, 2, 3]; println!("{:?}", v); } // 0O 1lI| {}[]'
JP_SAMPLE = "仮想モニタの可読性テスト：細かい漢字「鬱蜂纏驚」と、かな・カナ 0123 ABC。"


# ---------------------------------------------------------------------------
# 色空間変換・縮小
# ---------------------------------------------------------------------------

def srgb_to_linear(srgb: np.ndarray) -> np.ndarray:
    """sRGB 値 (0..1 の float) を linear 値 (0..1 の float64) に変換する (IEC 61966-2-1)。"""
    c = np.asarray(srgb, dtype=np.float64)
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def linear_to_srgb(linear: np.ndarray) -> np.ndarray:
    """linear 値 (0..1 の float) を sRGB 値 (0..1 の float64) に変換する (IEC 61966-2-1)。"""
    c = np.clip(np.asarray(linear, dtype=np.float64), 0.0, 1.0)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * c ** (1.0 / 2.4) - 0.055)


def u8_to_float(img: np.ndarray) -> np.ndarray:
    return np.asarray(img, dtype=np.float64) / 255.0


def float_to_u8(img: np.ndarray) -> np.ndarray:
    """0..1 の float を四捨五入 (half up) で uint8 にする。"""
    return np.floor(np.clip(img, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)


def box_downsample_2x(img: np.ndarray) -> np.ndarray:
    """(H, W, C) の float 配列を 2x2 ボックス平均で縮小する。H, W は偶数であること。"""
    h, w = img.shape[:2]
    if h % 2 or w % 2:
        raise ValueError(f"2x2 縮小には偶数サイズが必要です: {w}x{h}")
    return img.reshape(h // 2, 2, w // 2, 2, *img.shape[2:]).mean(axis=(1, 3))


def bilinear_resize(img: np.ndarray, out_w: int, out_h: int) -> np.ndarray:
    """(H, W, C) の float 配列を素のバイリニア補間でリサイズする (アンチエイリアスなし)。

    出力画素中心を入力座標へ写像し、周囲 4 画素だけで補間する。縮小時もフィルタ幅を
    広げないため、非整数倍縮小でのサンプリングの不均一さがそのまま残る。
    """
    in_h, in_w = img.shape[:2]
    sx = in_w / out_w
    sy = in_h / out_h
    xs = np.clip((np.arange(out_w) + 0.5) * sx - 0.5, 0.0, in_w - 1)
    ys = np.clip((np.arange(out_h) + 0.5) * sy - 0.5, 0.0, in_h - 1)
    x0 = np.floor(xs).astype(np.intp)
    y0 = np.floor(ys).astype(np.intp)
    x1 = np.minimum(x0 + 1, in_w - 1)
    y1 = np.minimum(y0 + 1, in_h - 1)
    fx = (xs - x0)[None, :, None]
    fy = (ys - y0)[:, None, None]

    top = img[y0][:, x0] * (1.0 - fx) + img[y0][:, x1] * fx
    bottom = img[y1][:, x0] * (1.0 - fx) + img[y1][:, x1] * fx
    return top * (1.0 - fy) + bottom * fy


def ssaa_linear_2x(rgb_u8: np.ndarray) -> np.ndarray:
    """sRGB uint8 -> linear -> 2x2 平均 -> sRGB uint8。"""
    return float_to_u8(linear_to_srgb(box_downsample_2x(srgb_to_linear(u8_to_float(rgb_u8)))))


def ssaa_srgbspace_2x(rgb_u8: np.ndarray) -> np.ndarray:
    """sRGB uint8 の値のまま 2x2 平均 -> uint8 (比較用の誤った方式)。"""
    return float_to_u8(box_downsample_2x(u8_to_float(rgb_u8)))


def resize_linear_bilinear(rgb_u8: np.ndarray, out_w: int, out_h: int) -> np.ndarray:
    """sRGB uint8 -> linear -> 素のバイリニア -> sRGB uint8。"""
    lin = srgb_to_linear(u8_to_float(rgb_u8))
    return float_to_u8(linear_to_srgb(bilinear_resize(lin, out_w, out_h)))


# ---------------------------------------------------------------------------
# 入出力
# ---------------------------------------------------------------------------

def load_rgb(path: Path, expected_size: tuple[int, int], label: str) -> np.ndarray:
    with Image.open(path) as im:
        if im.size != expected_size:
            raise ValueError(
                f"{label}: {path} のサイズは {im.size[0]}x{im.size[1]} です。"
                f"{expected_size[0]}x{expected_size[1]} が必要です"
            )
        return np.asarray(im.convert("RGB"), dtype=np.uint8)


def save_rgb(arr: np.ndarray, path: Path) -> None:
    """アルファなし (= 255 固定) の RGB PNG として保存する。"""
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(np.ascontiguousarray(arr, dtype=np.uint8)).save(path)
    print(f"wrote {path}")


# ---------------------------------------------------------------------------
# フォント
# ---------------------------------------------------------------------------

def find_font(candidates: list[tuple[str, str]], size: int) -> ImageFont.FreeTypeFont | None:
    for filename, family in candidates:
        path = FONTS_DIR / filename
        if not path.exists():
            continue
        index = 0
        while True:
            try:
                font = ImageFont.truetype(str(path), size, index=index)
            except OSError:
                break
            if family.lower() in font.getname()[0].lower():
                return font
            if not filename.lower().endswith(".ttc"):
                break
            index += 1
    return None


def label_font(size: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    font = find_font(MONO_FONT_CANDIDATES, size)
    if font is None:
        return ImageFont.load_default(size)
    return font


# ---------------------------------------------------------------------------
# パターン描画 (s = 描画倍率。1 でネイティブ、2 で SSAA 用の 2 倍描画)
# ---------------------------------------------------------------------------

def new_canvas(s: int, color: int = 0) -> tuple[Image.Image, ImageDraw.ImageDraw]:
    im = Image.new("RGB", (NATIVE_SIZE[0] * s, NATIVE_SIZE[1] * s), (color,) * 3)
    return im, ImageDraw.Draw(im)


def rect(draw: ImageDraw.ImageDraw, s: int, x: int, y: int, w: int, h: int, value: int) -> None:
    """ネイティブ座標で [x, x+w) x [y, y+h) を塗る。"""
    draw.rectangle([x * s, y * s, (x + w) * s - 1, (y + h) * s - 1], fill=(value,) * 3)


def text(draw: ImageDraw.ImageDraw, s: int, x: int, y: int, msg: str, font, value: int = 255) -> None:
    draw.text((x * s, y * s), msg, font=font, fill=(value,) * 3)


def draw_checker(im: Image.Image, s: int, x: int, y: int, w: int, h: int) -> None:
    """ネイティブ座標で 1px 白黒チェッカーを描く (左上は黒)。"""
    yy, xx = np.indices((h, w))
    tile = Image.fromarray(np.where((xx + yy) % 2 == 1, 255, 0).astype(np.uint8))
    if s != 1:
        tile = tile.resize((w * s, h * s), Image.Resampling.NEAREST)
    im.paste(tile.convert("RGB"), (x * s, y * s))


def pattern_p1_lines(s: int) -> Image.Image:
    im, draw = new_canvas(s)
    font = label_font(12 * s)

    # ラインペア (白黒、線幅 = 間隔)
    text(draw, s, 20, 8, "line pairs: vertical (top) / horizontal (bottom), width 1/2/3 px", font)
    bw, bh = 180, 110
    for k, width in enumerate((1, 2, 3)):
        x = 20 + k * (bw + 20)
        text(draw, s, x, 26, f"{width}px", font)
        rect(draw, s, x, 44, bw, bh, 0)
        for i in range(0, bw - width + 1, 2 * width):
            rect(draw, s, x + i, 44, min(width, bw - i), bh, 255)
        rect(draw, s, x, 44 + bh + 10, bw, bh, 0)
        for j in range(0, bh - width + 1, 2 * width):
            rect(draw, s, x, 44 + bh + 10 + j, bw, min(width, bh - j), 255)

    # 1px チェッカー
    text(draw, s, 640, 26, "1px checker", font)
    draw_checker(im, s, 640, 44, 230, 230)

    # ガンマ確認: 1px 交互ディザ / sRGB 188 / sRGB 128 (参考)
    gx, gy, gw, gh = 900, 44, 110, 230
    text(draw, s, gx, 8, "gamma: dither vs 188 should match", font)
    draw_checker(im, s, gx, gy, gw, gh)
    rect(draw, s, gx + gw, gy, gw, gh, 188)
    text(draw, s, gx, gy + gh + 4, "dither", font)
    text(draw, s, gx + gw, gy + gh + 4, "188", font)
    rect(draw, s, gx + 2 * gw + 20, gy, 60, gh, 128)
    text(draw, s, gx + 2 * gw + 20, gy + gh + 4, "128(ref)", font)

    # sRGB 17 段階調
    text(draw, s, 20, 310, "sRGB gray steps (17)", font)
    steps = 17
    pw = (NATIVE_SIZE[0] - 40) // steps
    for i in range(steps):
        v = min(255, round(i * 255 / (steps - 1)))
        x = 20 + i * pw
        rect(draw, s, x, 330, pw, 120, v)
        text(draw, s, x + 4, 456, str(v), font)

    # 大きめのディザ vs 188 (周辺視野での比較用)
    text(draw, s, 20, 500, "large patches: 1px dither | sRGB 188 | 1px dither", font)
    draw_checker(im, s, 20, 520, 400, 260)
    rect(draw, s, 420, 520, 440, 260, 188)
    draw_checker(im, s, 860, 520, 400, 260)
    return im


def pattern_p2_ruler(s: int) -> Image.Image:
    im, draw = new_canvas(s)
    font = label_font(12 * s)
    width = NATIVE_SIZE[0]

    # 水平ルーラー (上端と下端)
    for base_y, down in ((0, True), (NATIVE_SIZE[1], False)):
        for x in range(0, width, 10):
            length = 30 if x % 100 == 0 else (16 if x % 50 == 0 else 8)
            y = base_y if down else base_y - length
            rect(draw, s, x, y, 1, length, 255)
            if x % 100 == 0:
                ty = base_y + 34 if down else base_y - length - 20
                text(draw, s, x + 3, ty, str(x), font)

    # 周期 2..6px の縦縞ブロック (点灯幅 = 周期の半分、奇数周期は切り捨て)
    text(draw, s, 20, 80, "vertical stripes: period N px (on = floor(N/2))", font)
    periods = (2, 3, 4, 5, 6)
    bw, bh, gap = 220, 240, 28
    for k, period in enumerate(periods):
        x = 20 + k * (bw + gap)
        y = 130
        text(draw, s, x, y - 24, f"period {period}px", font)
        rect(draw, s, x, y, bw, bh, 0)
        on = period // 2
        for i in range(0, bw, period):
            rect(draw, s, x + i, y, min(on, bw - i), bh, 255)

    # 同じ周期の横縞
    text(draw, s, 20, 400, "horizontal stripes: period N px", font)
    for k, period in enumerate(periods):
        x = 20 + k * (bw + gap)
        y = 450
        text(draw, s, x, y - 24, f"period {period}px", font)
        rect(draw, s, x, y, bw, bh, 0)
        on = period // 2
        for j in range(0, bh, period):
            rect(draw, s, x, y + j, bw, min(on, bh - j), 255)
    return im


def pattern_p3_fonts(s: int) -> Image.Image:
    im, draw = new_canvas(s)
    label = label_font(10 * s)
    sizes = range(8, 21)
    y = 6
    for candidates, sample, title in (
        (MONO_FONT_CANDIDATES, MONO_SAMPLE, "mono"),
        (JP_FONT_CANDIDATES, JP_SAMPLE, "jp"),
    ):
        probe = find_font(candidates, 12)
        name = probe.getname()[0] if probe else "default (font not found)"
        text(draw, s, 8, y, f"[{title}] {name}", label, 160)
        y += 16
        for px in sizes:
            font = find_font(candidates, px * s) or ImageFont.load_default(px * s)
            text(draw, s, 8, y + (px - 10) // 2, f"{px:2d}px", label, 160)
            text(draw, s, 52, y, sample, font)
            y += round(px * 1.4)
        y += 10
    return im


PATTERNS = {
    "P1_lines": pattern_p1_lines,
    "P2_ruler": pattern_p2_ruler,
    "P3_fonts": pattern_p3_fonts,
}


# ---------------------------------------------------------------------------
# サブコマンド
# ---------------------------------------------------------------------------

def cmd_patterns(args: argparse.Namespace) -> int:
    out_dir: Path = args.out
    for name, fn in PATTERNS.items():
        native = np.asarray(fn(1), dtype=np.uint8)
        save_rgb(native, out_dir / f"{name}.png")
        hi = np.asarray(fn(2), dtype=np.uint8)
        save_rgb(ssaa_linear_2x(hi), out_dir / f"{name}_ssaa.png")
    return 0


def cmd_compare(args: argparse.Namespace) -> int:
    out_dir: Path = args.out
    native = load_rgb(args.native, NATIVE_SIZE, "--native")
    hidpi = load_rgb(args.hidpi, HIDPI_SIZE, "--hidpi")
    fhd = load_rgb(args.fhd, FHD_SIZE, "--fhd") if args.fhd else None

    save_rgb(native, out_dir / "A_native_1280x800.png")
    save_rgb(ssaa_linear_2x(hidpi), out_dir / "B_ssaa_linear_2560x1600_to_1280x800.png")
    save_rgb(ssaa_srgbspace_2x(hidpi), out_dir / "D_ssaa_srgbspace.png")
    if fhd is not None:
        save_rgb(
            resize_linear_bilinear(fhd, *FHD_OUT_SIZE),
            out_dir / "C_1920x1080_to_1280x720.png",
        )
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("patterns", help="1280x800 の合成パターンを出力する")
    p.add_argument("--out", type=Path, default=DEFAULT_OUT_DIR, help="出力先 (既定: tools/out)")
    p.set_defaults(func=cmd_patterns)

    c = sub.add_parser("compare", help="スクリーンショットから比較セットを生成する")
    c.add_argument("--native", type=Path, required=True, help="100%% スケールのスクショ (1280x800)")
    c.add_argument("--hidpi", type=Path, required=True, help="200%% スケールのスクショ (2560x1600)")
    c.add_argument("--fhd", type=Path, help="1920x1080 のスクショ (省略可)")
    c.add_argument("--out", type=Path, default=DEFAULT_OUT_DIR, help="出力先 (既定: tools/out)")
    c.set_defaults(func=cmd_compare)
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except (ValueError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
