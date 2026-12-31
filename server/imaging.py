from __future__ import annotations

import ctypes
import io
import logging
import subprocess
import warnings
from pathlib import Path

from PIL import Image, ImageEnhance, ImageOps

from server.autotune import suggest_processing

WIDTH = 800
HEIGHT = 480
PALETTE = (
    (255, 255, 255),  # 0: White
    (0, 0, 0),        # 1: Black
    (255, 0, 0),      # 2: Red
    (255, 255, 0),    # 3: Yellow
    (0, 255, 0),      # 4: Green
    (0, 0, 255),      # 5: Blue
)
# The same inks as measured on a real panel, which are far duller than the nominal
# colors above. From epdoptimize's "aitjcize-spectra6" palette.
PANEL_PALETTE = (
    (0xBE, 0xC8, 0xC8),
    (0x02, 0x02, 0x02),
    (0x87, 0x13, 0x00),
    (0xCD, 0xCA, 0x00),
    (0x27, 0x66, 0x3C),
    (0x05, 0x40, 0x9E),
)
Image.MAX_IMAGE_PIXELS = 100_000_000

# Uvicorn's own logger, so messages reach the container log without extra setup.
logger = logging.getLogger("uvicorn.error")

_C_LIB: ctypes.CDLL | None = None


class ImageProcessingError(ValueError):
    pass


class _CalibratedSettings(ctypes.Structure):
    # Mirrors Settings in dither_calibrated.c.
    _fields_ = [
        ("exposure", ctypes.c_uint8 * 256),
        ("tone", ctypes.c_uint8 * 256),
        ("saturation", ctypes.c_double),
        ("range_strength", ctypes.c_double),
        ("low_percentile", ctypes.c_double),
        ("high_percentile", ctypes.c_double),
        ("lab_matching", ctypes.c_int32),
        ("kernel", ctypes.c_int32),
        ("diffuse", ctypes.c_int32),
    ]


def _load_c_dither_lib() -> ctypes.CDLL | None:
    global _C_LIB
    if _C_LIB is not None:
        return _C_LIB

    module_dir = Path(__file__).resolve().parent
    so_path = module_dir / "_dither.so"
    sources = [module_dir / "dither_sierra_sorbet.c", module_dir / "dither_calibrated.c"]

    try:
        # Rebuild a library left over from before a source change.
        if not so_path.exists() or so_path.stat().st_mtime < max(p.stat().st_mtime for p in sources):
            subprocess.run(
                ["gcc", "-O3", "-shared", "-fPIC", *map(str, sources), "-o", str(so_path), "-lm"],
                check=True,
                capture_output=True,
                timeout=30,
            )
    except (OSError, subprocess.SubprocessError):
        pass

    if so_path.exists():
        try:
            lib = ctypes.CDLL(str(so_path))
            lib.dither_sierra_sorbet.argtypes = [
                ctypes.POINTER(ctypes.c_uint8),
                ctypes.c_int,
                ctypes.c_int,
                ctypes.POINTER(ctypes.c_uint8),
            ]
            lib.dither_sierra_sorbet.restype = None
            lib.dither_calibrated.argtypes = [
                ctypes.c_char_p,
                ctypes.c_int,
                ctypes.c_int,
                ctypes.c_char_p,
                ctypes.POINTER(_CalibratedSettings),
                ctypes.POINTER(ctypes.c_uint8),
            ]
            lib.dither_calibrated.restype = ctypes.c_int
            _C_LIB = lib
            return _C_LIB
        except (OSError, AttributeError):
            pass
    return None


def _dither_auto(image: Image.Image) -> bytes | None:
    """Dither with settings chosen for this image, or None without the C library."""
    lib = _load_c_dither_lib()
    if lib is None:
        logger.warning("C dithering library unavailable; using classic image processing")
        return None

    chosen = suggest_processing(image)
    logger.info("Image processing: %s", chosen)
    low, high = chosen.range_percentiles or (-1.0, -1.0)
    settings = _CalibratedSettings(
        exposure=(ctypes.c_uint8 * 256)(*chosen.exposure_lookup()),
        tone=(ctypes.c_uint8 * 256)(*chosen.tone_lookup()),
        saturation=chosen.saturation,
        range_strength=chosen.range_strength,
        low_percentile=low,
        high_percentile=high,
        lab_matching=chosen.lab_matching,
        kernel=chosen.kernel,
        diffuse=chosen.diffuse,
    )
    width, height = image.size
    palette = bytes(channel for color in PANEL_PALETTE for channel in color)
    indices = (ctypes.c_uint8 * (width * height))()
    if lib.dither_calibrated(image.tobytes(), width, height, palette, ctypes.byref(settings), indices):
        raise ImageProcessingError("Not enough memory to dither the image")
    return bytes(indices)


def _dither_sierra_sorbet_c(img_bytes: bytes, width: int, height: int) -> bytes:
    lib = _load_c_dither_lib()
    if lib is None:
        return _dither_sierra_sorbet_py(img_bytes, width, height)

    src_arr = (ctypes.c_uint8 * len(img_bytes)).from_buffer_copy(img_bytes)
    dst_arr = (ctypes.c_uint8 * (width * height))()
    lib.dither_sierra_sorbet(src_arr, width, height, dst_arr)
    return bytes(dst_arr)


def _dither_sierra_sorbet_py(img_bytes: bytes, width: int, height: int) -> bytes:
    # 6-color palette
    palette = [
        (255.0, 255.0, 255.0),
        (0.0, 0.0, 0.0),
        (255.0, 0.0, 0.0),
        (255.0, 255.0, 0.0),
        (0.0, 255.0, 0.0),
        (0.0, 0.0, 255.0),
    ]

    buf = [float(b) for b in img_bytes]
    out = bytearray(width * height)

    weight_r = 0.299
    weight_g = 0.587
    weight_b = 0.095

    for y in range(height):
        for x in range(width):
            idx = (y * width + x) * 3
            r = buf[idx]
            g = buf[idx + 1]
            b = buf[idx + 2]

            gray = r * 0.299 + g * 0.587 + b * 0.114

            if gray > 250.0:
                nearest_idx = 0
            elif gray < 5.0:
                nearest_idx = 1
            else:
                min_dist = 1e10
                nearest_idx = 0
                for i in range(6):
                    dr = (palette[i][0] - r) * weight_r
                    dg = (palette[i][1] - g) * weight_g
                    db = (palette[i][2] - b) * weight_b
                    dist = dr * dr + dg * dg + db * db

                    if i == 5 and gray > 200.0:
                        dist += 400.0

                    if dist < min_dist:
                        min_dist = dist
                        nearest_idx = i

            out[y * width + x] = nearest_idx

            er = r - palette[nearest_idx][0]
            eg = g - palette[nearest_idx][1]
            eb = b - palette[nearest_idx][2]

            if nearest_idx == 5:
                er *= 0.7
                eg *= 0.7
                eb *= 0.7

            if x + 1 < width:
                n = (y * width + (x + 1)) * 3
                buf[n] = min(255.0, max(0.0, buf[n] + er * (4.5 / 32.0)))
                buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (4.5 / 32.0)))
                buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (4.5 / 32.0)))

            if x + 2 < width:
                n = (y * width + (x + 2)) * 3
                buf[n] = min(255.0, max(0.0, buf[n] + er * (2.8 / 32.0)))
                buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (2.8 / 32.0)))
                buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (2.8 / 32.0)))

            if y + 1 < height:
                if x - 2 >= 0:
                    n = ((y + 1) * width + (x - 2)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (1.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (1.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (1.8 / 32.0)))

                if x - 1 >= 0:
                    n = ((y + 1) * width + (x - 1)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (3.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (3.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (3.8 / 32.0)))

                n = ((y + 1) * width + x) * 3
                buf[n] = min(255.0, max(0.0, buf[n] + er * (4.5 / 32.0)))
                buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (4.5 / 32.0)))
                buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (4.5 / 32.0)))

                if x + 1 < width:
                    n = ((y + 1) * width + (x + 1)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (3.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (3.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (3.8 / 32.0)))

                if x + 2 < width:
                    n = ((y + 1) * width + (x + 2)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (1.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (1.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (1.8 / 32.0)))

            if y + 2 < height:
                if x - 1 >= 0:
                    n = ((y + 2) * width + (x - 1)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (1.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (1.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (1.8 / 32.0)))

                n = ((y + 2) * width + x) * 3
                buf[n] = min(255.0, max(0.0, buf[n] + er * (2.8 / 32.0)))
                buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (2.8 / 32.0)))
                buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (2.8 / 32.0)))

                if x + 1 < width:
                    n = ((y + 2) * width + (x + 1)) * 3
                    buf[n] = min(255.0, max(0.0, buf[n] + er * (1.8 / 32.0)))
                    buf[n + 1] = min(255.0, max(0.0, buf[n + 1] + eg * (1.8 / 32.0)))
                    buf[n + 2] = min(255.0, max(0.0, buf[n + 2] + eb * (1.8 / 32.0)))

    return bytes(out)


def enhance_for_epaper(image: Image.Image) -> Image.Image:
    image = ImageEnhance.Contrast(image).enhance(1.2)
    image = ImageEnhance.Color(image).enhance(1.3)
    image = ImageEnhance.Brightness(image).enhance(1.05)
    return image


def encode_frame(
    source: bytes,
    width: int = WIDTH,
    height: int = HEIGHT,
    rotation: int = 0,
    processing: str = "auto",
) -> bytes:
    if width <= 0 or width % 2 != 0 or height <= 0:
        raise ImageProcessingError("Invalid frame dimensions")
    if rotation in (1, 2, 3):
        rotation *= 90
    if rotation not in (0, 90, 180, 270):
        raise ImageProcessingError("Invalid rotation: must be 0, 90, 180, or 270 degrees")

    try:
        with warnings.catch_warnings():
            warnings.simplefilter("error", Image.DecompressionBombWarning)
            with Image.open(io.BytesIO(source)) as opened:
                opened.load()
                oriented = ImageOps.exif_transpose(opened)
                rgba = oriented.convert("RGBA")
        target_size = (height, width) if rotation in (90, 270) else (width, height)
        fitted = ImageOps.fit(rgba, target_size, method=Image.Resampling.LANCZOS, centering=(0.5, 0.5))
        if rotation == 90:
            fitted = fitted.transpose(Image.Transpose.ROTATE_270)
        elif rotation == 180:
            fitted = fitted.transpose(Image.Transpose.ROTATE_180)
        elif rotation == 270:
            fitted = fitted.transpose(Image.Transpose.ROTATE_90)
        canvas = Image.new("RGBA", (width, height), (255, 255, 255, 255))
        canvas.alpha_composite(fitted)
        rgb_canvas = canvas.convert("RGB")
        indices = _dither_auto(rgb_canvas) if processing == "auto" else None
        if indices is None:
            rgb_canvas = enhance_for_epaper(rgb_canvas)
            indices = _dither_sierra_sorbet_c(rgb_canvas.tobytes(), width, height)
        return pack_nibbles(indices, width=width, height=height)
    except (
        EOFError,
        Image.DecompressionBombError,
        Image.DecompressionBombWarning,
        OSError,
        OverflowError,
        SyntaxError,
        ValueError,
    ) as exc:
        raise ImageProcessingError("Image could not be decoded safely") from exc


def pack_nibbles(indices: bytes, width: int = WIDTH, height: int = HEIGHT) -> bytes:
    if len(indices) != width * height or len(indices) % 2:
        raise ImageProcessingError("Pixel buffer has an invalid length")
    packed = bytearray(len(indices) // 2)
    for pixel in range(0, len(indices), 2):
        first = indices[pixel]
        second = indices[pixel + 1]
        if first > 5 or second > 5:
            raise ImageProcessingError("Pixel buffer contains an invalid palette index")
        packed[pixel // 2] = (first << 4) | second
    return bytes(packed)
