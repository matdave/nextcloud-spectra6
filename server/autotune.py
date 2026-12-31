"""Pick tone and dithering settings for an image from its measured statistics.

The classifier, its thresholds, and the per-kind settings are ported from
epdoptimize (https://github.com/paperlesspaper/epdoptimize), Apache-2.0; see
THIRD_PARTY_NOTICES.md. This is a set of heuristics, not machine learning.
"""

from __future__ import annotations

import math
from collections import Counter
from dataclasses import dataclass

from PIL import Image

MAX_SAMPLE_DIMENSION = 160

FLOYD_STEINBERG = 0
STUCKI = 1


@dataclass(frozen=True)
class Metrics:
    unique_color_ratio: float
    top_color_coverage: float
    palette_entropy: float
    flat_ratio: float
    soft_change_ratio: float
    strong_edge_ratio: float
    edge_density: float
    luma_std_dev: float
    luma_range: float
    saturation_std_dev: float
    dark_ratio: float
    light_ratio: float
    gray_ratio: float
    high_saturation_ratio: float
    photo_tile_ratio: float
    flat_tile_ratio: float
    text_tile_ratio: float
    gradient_tile_ratio: float


@dataclass(frozen=True)
class Processing:
    kind: str
    # Tone: multipliers of 1.0 are neutral. A curve replaces contrast when set.
    exposure: float = 1.0
    saturation: float = 1.0
    contrast: float = 1.0
    curve: tuple[float, float, float, float] | None = None  # strength, shadow, highlight, midpoint
    # Lightness fitting into the panel's black-to-white range; 0 disables it.
    range_strength: float = 0.0
    # Source lightness percentiles to stretch from; None uses the full 0-100 scale.
    range_percentiles: tuple[float, float] | None = None
    lab_matching: bool = False
    kernel: int = FLOYD_STEINBERG
    diffuse: bool = True

    def tone_lookup(self) -> bytes:
        """Contrast or S-curve applied to each byte value (exposure is separate)."""
        if self.curve is None:
            return bytes(_byte((value - 128) * self.contrast + 128) for value in range(256))
        strength, shadow, highlight, midpoint = self.curve
        shadow_exponent = _clamp(1 - strength * shadow * 1.5, 0.15, 3)
        highlight_exponent = _clamp(1 - strength * highlight, 0.15, 3)
        table = bytearray(256)
        for value in range(256):
            level = value / 255
            if level <= midpoint:
                level = (level / midpoint) ** shadow_exponent * midpoint
            else:
                span = 1 - midpoint
                level = midpoint + ((level - midpoint) / span) ** highlight_exponent * span
            table[value] = _byte(level * 255)
        return bytes(table)

    def exposure_lookup(self) -> bytes:
        return bytes(_byte(value * self.exposure) for value in range(256))


def suggest_processing(image: Image.Image) -> Processing:
    metrics = measure(image)
    photo_score = _photo_score(metrics)
    scores = _kind_scores(metrics, photo_score)
    return _settings_for(max(scores, key=scores.__getitem__), metrics, photo_score)


def measure(image: Image.Image) -> Metrics:
    """Measure an RGB image on a small grid (at most 160 samples per side)."""
    scale = min(1.0, MAX_SAMPLE_DIMENSION / max(image.size))
    width = max(1, round(image.width * scale))
    height = max(1, round(image.height * scale))
    # Nearest sampling keeps hard edges and flat colors, which the metrics rely on.
    raw = image.convert("RGB").resize((width, height), Image.Resampling.NEAREST).tobytes()
    pixels = list(zip(raw[0::3], raw[1::3], raw[2::3]))
    count = len(pixels)

    lumas = [r * 0.2126 + g * 0.7152 + b * 0.0722 for r, g, b in pixels]
    saturations = [(max(p) - min(p)) / max(p) if max(p) else 0.0 for p in pixels]
    colors = [(r >> 3) << 10 | (g >> 3) << 5 | b >> 3 for r, g, b in pixels]

    # Neighbor changes: 0 flat, 1 soft, 2 strong. None marks the image border.
    right = [
        _change(pixels[i], pixels[i + 1]) if (i + 1) % width else None for i in range(count)
    ]
    down = [
        _change(pixels[i], pixels[i + width]) if i + width < count else None for i in range(count)
    ]
    changes = Counter(right) + Counter(down)
    neighbors = changes[0] + changes[1] + changes[2]

    color_counts = Counter(colors)
    entropy = -sum(n / count * math.log2(n / count) for n in color_counts.values())
    ordered = sorted(lumas)

    edges = 0
    for y in range(1, height - 1):
        for i in range(y * width + 1, (y + 1) * width - 1):
            if math.hypot(lumas[i + 1] - lumas[i - 1], lumas[i + width] - lumas[i - width]) >= 42:
                edges += 1
    interior = max(0, width - 2) * max(0, height - 2)

    photo, flat, text, gradient = _tile_ratios(
        width, height, lumas, saturations, colors, right, down
    )
    return Metrics(
        unique_color_ratio=len(color_counts) / count,
        top_color_coverage=sum(n for _, n in color_counts.most_common(8)) / count,
        palette_entropy=entropy / math.log2(max(2, len(color_counts))),
        flat_ratio=changes[0] / neighbors if neighbors else 1.0,
        soft_change_ratio=changes[1] / neighbors if neighbors else 0.0,
        strong_edge_ratio=changes[2] / neighbors if neighbors else 0.0,
        edge_density=edges / interior if interior else 0.0,
        luma_std_dev=_std_dev(lumas),
        luma_range=ordered[round((count - 1) * 0.95)] - ordered[round((count - 1) * 0.05)],
        saturation_std_dev=_std_dev(saturations),
        dark_ratio=sum(v <= 36 for v in lumas) / count,
        light_ratio=sum(v >= 220 for v in lumas) / count,
        gray_ratio=sum(v <= 0.08 for v in saturations) / count,
        high_saturation_ratio=sum(v >= 0.72 for v in saturations) / count,
        photo_tile_ratio=photo,
        flat_tile_ratio=flat,
        text_tile_ratio=text,
        gradient_tile_ratio=gradient,
    )


def _tile_ratios(
    width: int,
    height: int,
    lumas: list[float],
    saturations: list[float],
    colors: list[int],
    right: list[int | None],
    down: list[int | None],
) -> tuple[float, float, float, float]:
    size = max(8, min(width, height) // 10)
    tiles = photo = flat = text = gradient = 0
    for top in range(0, height, size):
        bottom = min(height, top + size)
        for left in range(0, width, size):
            edge = min(width, left + size)
            indices = [y * width + x for y in range(top, bottom) for x in range(left, edge)]
            count = len(indices)
            if count < max(12, size * size / 4):
                continue
            tiles += 1
            changes = Counter(right[i] for i in indices if i % width != edge - 1)
            changes.update(down[i] for i in indices if i // width != bottom - 1)
            neighbors = sum(changes.values())
            flat_ratio = changes[0] / neighbors if neighbors else 1.0
            soft_ratio = changes[1] / neighbors if neighbors else 0.0
            strong_ratio = changes[2] / neighbors if neighbors else 0.0
            std_dev = _std_dev([lumas[i] for i in indices])
            unique_ratio = len({colors[i] for i in indices}) / count
            gray_ratio = sum(saturations[i] <= 0.08 for i in indices) / count

            text += strong_ratio >= 0.16 and gray_ratio >= 0.55 and std_dev >= 38
            flat += unique_ratio <= 0.12 and flat_ratio >= 0.62
            photo += unique_ratio >= 0.18 and std_dev >= 18 and flat_ratio <= 0.68
            gradient += soft_ratio >= 0.38 and strong_ratio <= 0.16 and std_dev >= 12
    if not tiles:
        return 0.0, 0.0, 0.0, 0.0
    return photo / tiles, flat / tiles, text / tiles, gradient / tiles


def _photo_score(m: Metrics) -> float:
    desaturated_photo = min(
        _ramp(m.gray_ratio, 0.45, 0.75),
        _ramp(m.photo_tile_ratio, 0.34, 0.58),
        _ramp(m.luma_std_dev, 48, 76),
        _ramp(1 - m.flat_ratio, 0.34, 0.58),
        _ramp(m.palette_entropy, 0.62, 0.88),
    )
    hard_edges = _ramp(m.strong_edge_ratio, 0.28, 0.58) if m.flat_ratio > 0.35 else 0.0
    return _clamp(
        _ramp(m.unique_color_ratio, 0.08, 0.35) * 0.34
        + _ramp(m.soft_change_ratio, 0.18, 0.48) * 0.22
        + _ramp(1 - m.flat_ratio, 0.2, 0.65) * 0.16
        + _ramp(m.luma_std_dev, 24, 72) * 0.1
        + _ramp(m.saturation_std_dev, 0.08, 0.26) * 0.06
        + _ramp(m.palette_entropy, 0.55, 0.9) * 0.07
        + _ramp(m.photo_tile_ratio, 0.18, 0.62) * 0.13
        + desaturated_photo * 0.24
        - _ramp(m.flat_ratio, 0.55, 0.88) * 0.12
        - _ramp(m.top_color_coverage, 0.45, 0.86) * 0.1
        - hard_edges * 0.08
    )


def _kind_scores(m: Metrics, photo_score: float) -> dict[str, float]:
    scores = {
        "photo": photo_score * 0.55
        + _ramp(m.photo_tile_ratio, 0.12, 0.62) * 0.25
        + _ramp(m.palette_entropy, 0.55, 0.9) * 0.12
        + _ramp(m.soft_change_ratio, 0.22, 0.48) * 0.08,
        "low_contrast_photo": photo_score * 0.38
        + _ramp(34 - m.luma_std_dev, 0, 22) * 0.24
        + _ramp(92 - m.luma_range, 0, 72) * 0.22
        + _ramp(m.gradient_tile_ratio, 0.16, 0.55) * 0.18
        + _ramp(m.soft_change_ratio, 0.24, 0.5) * 0.1,
        "high_contrast_photo": photo_score * 0.42
        + _ramp(m.luma_std_dev, 58, 92) * 0.3
        + _ramp(m.dark_ratio + m.light_ratio, 0.18, 0.42) * 0.18
        + _ramp(m.photo_tile_ratio, 0.18, 0.58) * 0.1,
        "illustration": (1 - photo_score) * 0.32
        + _ramp(m.flat_ratio, 0.52, 0.9) * 0.2
        + _ramp(m.top_color_coverage, 0.38, 0.85) * 0.22
        + _ramp(m.flat_tile_ratio, 0.18, 0.72) * 0.18
        + _ramp(m.high_saturation_ratio, 0.08, 0.38) * 0.08,
        "line_art": _ramp(m.gray_ratio, 0.48, 0.9) * 0.28
        + _ramp(m.edge_density, 0.05, 0.22) * 0.24
        + _ramp(m.flat_ratio, 0.5, 0.86) * 0.18
        + _ramp(m.top_color_coverage, 0.45, 0.9) * 0.18
        + _ramp(0.16 - m.high_saturation_ratio, 0, 0.16) * 0.12
        - _ramp(m.photo_tile_ratio, 0.32, 0.58) * 0.14,
        "text": _ramp(m.text_tile_ratio, 0.05, 0.35) * 0.32
        + _ramp(m.edge_density, 0.06, 0.24) * 0.22
        + _ramp(m.gray_ratio, 0.42, 0.86) * 0.16
        + _ramp(m.top_color_coverage, 0.42, 0.86) * 0.16
        + _ramp(m.flat_tile_ratio, 0.12, 0.58) * 0.14,
        "pixel_art": _ramp(m.flat_ratio, 0.62, 0.94) * 0.25
        + _ramp(m.top_color_coverage, 0.5, 0.92) * 0.24
        + _ramp(m.flat_tile_ratio, 0.25, 0.82) * 0.2
        + _ramp(m.high_saturation_ratio, 0.08, 0.45) * 0.16
        + _ramp(0.22 - m.soft_change_ratio, 0, 0.22) * 0.15,
    }
    return {kind: _clamp(score) for kind, score in scores.items()}


def _settings_for(kind: str, m: Metrics, photo_score: float) -> Processing:
    if kind == "photo":
        if m.luma_std_dev <= 42:
            return Processing(
                kind,
                exposure=1.04,
                saturation=1.12,
                curve=(0.66, 0.05, -1.2, 0.49),
                range_strength=0.68,
                range_percentiles=(0.01, 0.99),
            )
        return Processing(kind, range_strength=0.78 if m.luma_std_dev >= 70 else 0.7)
    if kind == "low_contrast_photo":
        return Processing(kind, range_strength=1.0, lab_matching=True)
    if kind == "high_contrast_photo":
        return Processing(kind, saturation=1.05, range_strength=0.85, kernel=STUCKI)
    if kind == "illustration":
        return Processing(
            kind,
            exposure=1.06,
            saturation=1.35 if m.high_saturation_ratio >= 0.28 else 1.45,
            curve=(0.68, 0.06, -1.2, 0.5),
        )

    diffuse = not _can_skip_dithering(m, photo_score)
    if kind == "text":
        return Processing(
            kind,
            exposure=1.04,
            saturation=0.85 if m.gray_ratio >= 0.7 else 1.0,
            contrast=1.2,
            range_strength=0.72,
            lab_matching=True,
            diffuse=diffuse,
        )
    if kind == "line_art":
        faint = m.luma_range <= 96
        return Processing(
            kind,
            saturation=0.75,
            contrast=1.42 if faint else 1.25,
            range_strength=0.9 if faint else 0.65,
            range_percentiles=(0.02, 0.98) if faint else None,
            lab_matching=True,
            diffuse=diffuse,
        )
    return Processing(kind, diffuse=diffuse)


def _can_skip_dithering(m: Metrics, photo_score: float) -> bool:
    """Only very flat artwork survives plain palette mapping without banding."""
    if (
        photo_score >= 0.34
        or m.photo_tile_ratio >= 0.1
        or m.gradient_tile_ratio >= 0.08
        or m.soft_change_ratio >= 0.28
    ):
        return False
    if m.flat_ratio < 0.7 or m.top_color_coverage < 0.72 or m.palette_entropy > 0.72:
        return False
    text = m.text_tile_ratio >= 0.16 and m.edge_density >= 0.1 and m.gray_ratio >= 0.5
    line_art = m.gray_ratio >= 0.76 and m.edge_density >= 0.12 and m.high_saturation_ratio <= 0.08
    pixel_art = (
        m.flat_ratio >= 0.78
        and m.flat_tile_ratio >= 0.44
        and m.top_color_coverage >= 0.78
        and m.soft_change_ratio <= 0.16
    )
    return text or line_art or pixel_art


def _change(a: tuple[int, int, int], b: tuple[int, int, int]) -> int:
    squared = (a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2
    return 0 if squared <= 4**2 else 1 if squared <= 28**2 else 2


def _std_dev(values: list[float]) -> float:
    mean = sum(values) / len(values)
    return math.sqrt(sum((v - mean) ** 2 for v in values) / len(values))


def _clamp(value: float, low: float = 0.0, high: float = 1.0) -> float:
    return min(high, max(low, value))


def _ramp(value: float, low: float, high: float) -> float:
    return _clamp((value - low) / (high - low))


def _byte(value: float) -> int:
    return int(_clamp(value, 0, 255) + 0.5)
