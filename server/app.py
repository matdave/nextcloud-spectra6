from __future__ import annotations

import hashlib
import hmac
import random
from contextlib import asynccontextmanager
from typing import Callable

from fastapi import FastAPI, HTTPException, Request, Response

from server.config import ConfigurationError, Settings
from server.imaging import ImageProcessingError, encode_frame
from server.nextcloud import NextcloudClient, NextcloudError


ClientFactory = Callable[[Settings], NextcloudClient]


def create_app(
    settings: Settings | None = None,
    client_factory: ClientFactory = NextcloudClient,
) -> FastAPI:
    @asynccontextmanager
    async def lifespan(app: FastAPI):
        if app.state.settings is None:
            app.state.settings = Settings.from_env()
        yield

    app = FastAPI(
        title="Spectra 6 Frame Service",
        docs_url=None,
        redoc_url=None,
        openapi_url=None,
        lifespan=lifespan,
    )
    app.state.settings = settings
    app.state.client_factory = client_factory

    @app.get("/healthz", include_in_schema=False)
    def health() -> dict[str, str]:
        return {"status": "ok"}

    @app.get("/v1/frame")
    def get_frame(request: Request) -> Response:
        active_settings: Settings = request.app.state.settings
        authorization = request.headers.get("Authorization", "")
        if not authorization.startswith("Bearer "):
            raise HTTPException(status_code=401, detail="Invalid device credentials")
        device_key = authorization.removeprefix("Bearer ")
        if not device_key or any(character.isspace() for character in device_key):
            raise HTTPException(status_code=401, detail="Invalid device credentials")
        digest = hashlib.sha256(device_key.encode("utf-8")).hexdigest()
        if not any(hmac.compare_digest(digest, known) for known in active_settings.device_key_hashes):
            raise HTTPException(status_code=401, detail="Invalid device credentials")

        try:
            with request.app.state.client_factory(active_settings) as nextcloud:
                tag_id = nextcloud.find_tag_id(active_settings.nextcloud_tag)
                if tag_id is None:
                    return _no_content()
                images = nextcloud.list_tagged_images(tag_id, active_settings.nextcloud_tag)
                if not images:
                    return _no_content()
                random.SystemRandom().shuffle(images)
                for image in images[: active_settings.max_candidates]:
                    try:
                        payload = encode_frame(nextcloud.download_image(image))
                    except (ImageProcessingError, NextcloudError):
                        continue
                    return Response(
                        content=payload,
                        media_type="application/vnd.spectra6.frame",
                        headers={
                            "X-Frame-Format": "spectra6-4bpp-v1",
                            "X-Frame-Width": "800",
                            "X-Frame-Height": "480",
                            "Cache-Control": "no-store",
                        },
                    )
        except (NextcloudError, ConfigurationError):
            raise HTTPException(status_code=503, detail="Photo service temporarily unavailable") from None
        raise HTTPException(status_code=503, detail="No tagged image could be processed")

    return app


def _no_content() -> Response:
    return Response(status_code=204, headers={"Cache-Control": "no-store"})


app = create_app()