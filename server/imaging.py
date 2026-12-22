from __future__ import annotations

import io
import warnings

from PIL import Image, ImageOps


WIDTH = 800
HEIGHT = 480
PALETTE = (
    (255, 255, 255),
    (0, 0, 0),
    (255, 0, 0),
    (255, 255, 0),
    (0, 255, 0),
    (0, 0, 255),
)
Image.MAX_IMAGE_PIXELS = 100_000_000


class ImageProcessingError(ValueError):
    pass


def encode_frame(
    source: bytes,
    width: int = WIDTH,
    height: int = HEIGHT,
    rotation: int = 0,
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
        palette = Image.new("P", (1, 1))
        palette_values = [value for color in PALETTE for value in color]
        palette_values.extend([255, 255, 255] * (256 - len(PALETTE)))
        palette.putpalette(palette_values)
        indexed = canvas.convert("RGB").quantize(
            palette=palette,
            dither=Image.Dither.FLOYDSTEINBERG,
        )
        return pack_nibbles(indexed.tobytes(), width=width, height=height)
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