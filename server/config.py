from __future__ import annotations

import os
import re
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import urlsplit


class ConfigurationError(ValueError):
    pass


def _read_setting(name: str, environ: dict[str, str]) -> str | None:
    secret_file = environ.get(f"{name}_FILE")
    if secret_file:
        try:
            return Path(secret_file).read_text(encoding="utf-8").strip()
        except OSError as exc:
            raise ConfigurationError(f"Unable to read configured {name} file") from exc
    value = environ.get(name)
    return value.strip() if value else None


def _read_hashes(environ: dict[str, str]) -> tuple[str, ...]:
    raw = _read_setting("DEVICE_KEY_HASHES", environ)
    if raw is None:
        raise ConfigurationError("DEVICE_KEY_HASHES or DEVICE_KEY_HASHES_FILE is required")

    hashes = tuple(value.lower() for value in re.split(r"[,\s]+", raw) if value)
    if not hashes or any(re.fullmatch(r"[0-9a-f]{64}", value) is None for value in hashes):
        raise ConfigurationError("Device key hashes must be SHA-256 hex digests")
    return hashes


@dataclass(frozen=True)
class Settings:
    nextcloud_url: str
    nextcloud_username: str
    nextcloud_app_password: str
    nextcloud_tag: str
    device_key_hashes: tuple[str, ...]
    max_image_bytes: int = 15 * 1024 * 1024
    max_report_bytes: int = 2 * 1024 * 1024
    max_candidates: int = 30
    timeout_seconds: float = 12.0
    image_processing: str = "auto"

    @classmethod
    def from_env(cls, environ: dict[str, str] | None = None) -> Settings:
        values = os.environ if environ is None else environ
        required = {
            "NEXTCLOUD_URL": _read_setting("NEXTCLOUD_URL", values),
            "NEXTCLOUD_USERNAME": _read_setting("NEXTCLOUD_USERNAME", values),
            "NEXTCLOUD_APP_PASSWORD": _read_setting("NEXTCLOUD_APP_PASSWORD", values),
            "NEXTCLOUD_TAG": _read_setting("NEXTCLOUD_TAG", values),
        }
        missing = [name for name, value in required.items() if not value]
        if missing:
            raise ConfigurationError(f"Missing required settings: {', '.join(missing)}")

        parsed_url = urlsplit(required["NEXTCLOUD_URL"] or "")
        if parsed_url.scheme != "https" or not parsed_url.hostname or parsed_url.username or parsed_url.password:
            raise ConfigurationError("NEXTCLOUD_URL must be an HTTPS URL without embedded credentials")
        if parsed_url.query or parsed_url.fragment:
            raise ConfigurationError("NEXTCLOUD_URL must not include a query or fragment")

        image_processing = values.get("IMAGE_PROCESSING", "").strip().lower() or "auto"
        if image_processing not in ("auto", "classic"):
            raise ConfigurationError("IMAGE_PROCESSING must be auto or classic")

        return cls(
            nextcloud_url=(required["NEXTCLOUD_URL"] or "").rstrip("/"),
            nextcloud_username=required["NEXTCLOUD_USERNAME"] or "",
            nextcloud_app_password=required["NEXTCLOUD_APP_PASSWORD"] or "",
            nextcloud_tag=required["NEXTCLOUD_TAG"] or "",
            device_key_hashes=_read_hashes(values),
            max_image_bytes=_positive_int(values, "MAX_IMAGE_BYTES", 15 * 1024 * 1024),
            max_report_bytes=_positive_int(values, "MAX_REPORT_BYTES", 2 * 1024 * 1024),
            max_candidates=_positive_int(values, "MAX_CANDIDATES", 30),
            timeout_seconds=_positive_float(values, "REQUEST_TIMEOUT_SECONDS", 12.0),
            image_processing=image_processing,
        )


def _positive_int(environ: dict[str, str], name: str, default: int) -> int:
    try:
        value = int(environ.get(name, default))
    except ValueError as exc:
        raise ConfigurationError(f"{name} must be a positive integer") from exc
    if value < 1:
        raise ConfigurationError(f"{name} must be a positive integer")
    return value


def _positive_float(environ: dict[str, str], name: str, default: float) -> float:
    try:
        value = float(environ.get(name, default))
    except ValueError as exc:
        raise ConfigurationError(f"{name} must be a positive number") from exc
    if value <= 0:
        raise ConfigurationError(f"{name} must be a positive number")
    return value