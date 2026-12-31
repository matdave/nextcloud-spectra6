import asyncio
import hashlib
import io

import httpx
import pytest
from PIL import Image, ImageDraw

from server import imaging
from server.app import create_app
from server.autotune import suggest_processing
from server.config import ConfigurationError, Settings
from server.imaging import (
    ImageProcessingError,
    _dither_sierra_sorbet_c,
    _dither_sierra_sorbet_py,
    encode_frame,
    pack_nibbles,
)
from server.nextcloud import NextcloudClient, TaggedImage


DEVICE_KEY = "frame-test-key"
SETTINGS = Settings(
    nextcloud_url="https://cloud.example.test",
    nextcloud_username="frame-reader",
    nextcloud_app_password="app-password",
    nextcloud_tag="Frame",
    device_key_hashes=(hashlib.sha256(DEVICE_KEY.encode()).hexdigest(),),
)


def png_image(color: tuple[int, int, int] = (255, 0, 0)) -> bytes:
    image = Image.new("RGB", (40, 30), color)
    data = io.BytesIO()
    image.save(data, format="PNG")
    return data.getvalue()


def request_frame(
    app,
    authorization: str,
    params: dict[str, str | int] | None = None,
    headers: dict[str, str] | None = None,
) -> httpx.Response:
    req_headers = {"Authorization": authorization}
    if headers:
        req_headers.update(headers)

    async def perform_request() -> httpx.Response:
        transport = httpx.ASGITransport(app=app)
        async with httpx.AsyncClient(transport=transport, base_url="http://test") as client:
            return await client.get("/v1/frame", params=params, headers=req_headers)

    return asyncio.run(perform_request())


class FakeNextcloud:
    def __init__(self, _settings: Settings, *, has_image: bool = True, image_data: bytes | None = None):
        self.has_image = has_image
        self.image_data = image_data if image_data is not None else png_image()

    def __enter__(self):
        return self

    def __exit__(self, *_args):
        return None

    def find_tag_id(self, _tag_name: str) -> str:
        return "12"

    def list_tagged_images(self, _tag_id: str, _tag_name: str):
        if not self.has_image:
            return []
        return [TaggedImage("https://cloud.example.test/image.png", "image/png", len(self.image_data))]

    def download_image(self, _image):
        return self.image_data


def test_frame_requires_a_valid_device_key() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings))
    response = request_frame(app, "Bearer wrong-key")
    assert response.status_code == 401


def test_success_returns_exact_frame_contract() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings))
    response = request_frame(app, f"Bearer {DEVICE_KEY}")
    assert response.status_code == 200
    assert response.headers["content-type"] == "application/vnd.spectra6.frame"
    assert response.headers["x-frame-format"] == "spectra6-4bpp-v1"
    assert len(response.content) == 192_000
    center_pixel = (480 // 2) * 800 + (800 // 2)
    assert (response.content[center_pixel // 2] >> 4) == 2


def test_no_tagged_images_returns_no_content() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings, has_image=False))
    response = request_frame(app, f"Bearer {DEVICE_KEY}")
    assert response.status_code == 204
    assert not response.content


def test_frame_pixels_are_packed_high_nibble_first() -> None:
    indices = bytes([1, 5]) * (800 * 480 // 2)
    payload = pack_nibbles(indices)
    assert len(payload) == 192_000
    assert payload[0] == 0x15


def test_high_resolution_camera_photo_is_processed() -> None:
    # 12MP photo (e.g. 4032 x 3024)
    image = Image.new("RGB", (4032, 3024), (255, 0, 0))
    data = io.BytesIO()
    image.save(data, format="JPEG")
    payload = encode_frame(data.getvalue())
    assert len(payload) == 192_000


def test_image_is_cropped_to_fill_display() -> None:
    # Square aspect ratio should crop to 800x480 without white borders
    image = Image.new("RGB", (300, 300), (255, 0, 0))
    data = io.BytesIO()
    image.save(data, format="PNG")
    payload = encode_frame(data.getvalue())
    assert len(payload) == 192_000
    # Corner pixel at (0, 0) should be red (palette index 2), not white border (palette index 0)
    assert (payload[0] >> 4) == 2


def test_oversized_image_is_rejected(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(Image, "MAX_IMAGE_PIXELS", 2)
    with pytest.raises(ImageProcessingError):
        encode_frame(png_image())


def test_tag_report_filters_candidates_and_rejects_external_urls() -> None:
    report_seen = False
    root = """<d:multistatus xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">
      <d:response><d:href>/remote.php/dav/files/frame-reader/photo.png</d:href>
        <d:propstat><d:prop><d:getcontenttype>image/png</d:getcontenttype>
          <d:getcontentlength>100</d:getcontentlength><d:resourcetype/>
          </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>
      </d:response>
      <d:response><d:href>/remote.php/dav/files/frame-reader/folder</d:href>
        <d:propstat><d:prop><d:getcontenttype>httpd/unix-directory</d:getcontenttype>
          <d:getcontentlength>100</d:getcontentlength><d:resourcetype><d:collection/></d:resourcetype>
          </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>
      </d:response>
      <d:response><d:href>https://attacker.example/file.png</d:href>
        <d:propstat><d:prop><d:getcontenttype>image/png</d:getcontenttype>
          <d:getcontentlength>100</d:getcontentlength><d:resourcetype/>
          </d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>
      </d:response>
    </d:multistatus>""".encode()

    def handler(request: httpx.Request) -> httpx.Response:
        nonlocal report_seen
        if request.method == "REPORT":
            report_seen = True
            assert b"<oc:filter-files" in request.content
            assert b"<oc:systemtag>12</oc:systemtag>" in request.content
            return httpx.Response(207, content=root)
        pytest.fail(f"Unexpected DAV request: {request.method}")

    settings = Settings(**{**SETTINGS.__dict__, "nextcloud_username": "frame-reader"})
    http = httpx.Client(transport=httpx.MockTransport(handler), follow_redirects=False)
    with NextcloudClient(settings, client=http) as nextcloud:
        images = nextcloud.list_tagged_images("12", "Frame")
    http.close()
    assert report_seen
    assert len(images) == 1
    assert images[0].url == "https://cloud.example.test/remote.php/dav/files/frame-reader/photo.png"


def test_invalid_image_does_not_produce_a_frame() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings, image_data=b"not an image"))
    response = request_frame(app, f"Bearer {DEVICE_KEY}")
    assert response.status_code == 503


def test_custom_resolution_and_rotation_query_params() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings))
    response = request_frame(app, f"Bearer {DEVICE_KEY}", params={"width": 600, "height": 400, "rotation": 90})
    assert response.status_code == 200
    assert response.headers["x-frame-width"] == "600"
    assert response.headers["x-frame-height"] == "400"
    assert len(response.content) == 600 * 400 // 2


def test_custom_resolution_and_rotation_headers() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings))
    response = request_frame(
        app,
        f"Bearer {DEVICE_KEY}",
        headers={"X-Frame-Width": "480", "X-Frame-Height": "800", "X-Frame-Rotation": "180"},
    )
    assert response.status_code == 200
    assert response.headers["x-frame-width"] == "480"
    assert response.headers["x-frame-height"] == "800"
    assert len(response.content) == 480 * 800 // 2


def test_invalid_dimensions_or_rotation_rejected() -> None:
    app = create_app(SETTINGS, lambda settings: FakeNextcloud(settings))
    # Odd width
    response = request_frame(app, f"Bearer {DEVICE_KEY}", params={"width": 801, "height": 480})
    assert response.status_code == 400

    # Negative height
    response = request_frame(app, f"Bearer {DEVICE_KEY}", params={"width": 800, "height": -480})
    assert response.status_code == 400

    # Invalid rotation
    response = request_frame(app, f"Bearer {DEVICE_KEY}", params={"rotation": 45})
    assert response.status_code == 400


def test_encode_frame_rotations() -> None:
    # Top half blue (palette 5), bottom half red (palette 2) on a 100x100 image
    img = Image.new("RGB", (100, 100), (0, 0, 255))
    for y in range(50, 100):
        for x in range(100):
            img.putpixel((x, y), (255, 0, 0))
    data = io.BytesIO()
    img.save(data, format="PNG")
    raw = data.getvalue()

    # 0 degrees: top-left is blue (5), bottom-left is red (2)
    payload_0 = encode_frame(raw, width=100, height=100, rotation=0)
    assert (payload_0[0] >> 4) == 5
    bottom_left_idx = (99 * 100 + 0) // 2
    assert (payload_0[bottom_left_idx] >> 4) == 2

    # 180 degrees: top-left is red (2), bottom-left is blue (5)
    payload_180 = encode_frame(raw, width=100, height=100, rotation=180)
    assert (payload_180[0] >> 4) == 2
    assert (payload_180[bottom_left_idx] >> 4) == 5


def test_sierra_sorbet_palette_and_snapping() -> None:
    # Test solid colors map to respective indices:
    # 0: White, 1: Black, 2: Red, 3: Yellow, 4: Green, 5: Blue
    test_colors = [
        ((255, 255, 255), 0),
        ((0, 0, 0), 1),
        ((255, 0, 0), 2),
        ((255, 255, 0), 3),
        ((0, 255, 0), 4),
        ((0, 0, 255), 5),
    ]
    for color, expected_idx in test_colors:
        raw = png_image(color)
        payload = encode_frame(raw, width=20, height=20)
        assert (payload[0] >> 4) == expected_idx


def test_dither_c_and_py_parity() -> None:
    # Ensure C library and pure Python fallback produce identical output
    img = Image.new("RGB", (30, 20), (120, 180, 220))
    raw_rgb = img.tobytes()
    c_out = _dither_sierra_sorbet_c(raw_rgb, 30, 20)
    py_out = _dither_sierra_sorbet_py(raw_rgb, 30, 20)
    assert c_out == py_out


def noisy_photo(low: int, high: int) -> Image.Image:
    """Smooth color variation with grain, which reads as photographic."""
    noise = [Image.effect_noise((800, 480), 60).resize((800, 480)) for _ in range(3)]
    ramp = Image.linear_gradient("L").resize((800, 480))
    channels = [Image.blend(ramp, layer, 0.4) for layer in noise]
    return Image.merge("RGB", channels).point(lambda v: low + v * (high - low) // 255)


def text_page() -> Image.Image:
    image = Image.new("RGB", (800, 480), "white")
    draw = ImageDraw.Draw(image)
    for y in range(10, 470, 30):
        for x in range(10, 780, 20):
            draw.rectangle((x, y, x + 5, y + 12), fill="black")
    return image


def test_auto_settings_depend_on_image_content() -> None:
    photo = suggest_processing(noisy_photo(0, 255))
    assert photo.kind == "photo"
    assert photo.diffuse

    faded = suggest_processing(noisy_photo(110, 150))
    assert faded.kind == "low_contrast_photo"
    assert faded.lab_matching

    page = suggest_processing(text_page())
    assert page.kind in ("text", "line_art")
    assert not page.diffuse


def test_auto_mode_keeps_a_blue_sky_blue() -> None:
    # Classic mode dithers sky blue with green ink, which looks teal on the panel.
    sky = png_image((70, 150, 235))
    used = {}
    for mode in ("auto", "classic"):
        payload = encode_frame(sky, width=100, height=100, processing=mode)
        indices = [nibble for byte in payload for nibble in (byte >> 4, byte & 15)]
        used[mode] = indices.count(4) / len(indices)
    assert used["auto"] < 0.1 < used["classic"]


def test_auto_mode_falls_back_to_classic_without_c_library(monkeypatch: pytest.MonkeyPatch) -> None:
    source = png_image((120, 180, 220))
    expected = encode_frame(source, width=40, height=30, processing="classic")
    monkeypatch.setattr(imaging, "_load_c_dither_lib", lambda: None)
    assert encode_frame(source, width=40, height=30, processing="auto") == expected


@pytest.mark.parametrize("size", [(2, 1), (2, 2), (4, 3)])
def test_auto_mode_handles_tiny_frames(size: tuple[int, int]) -> None:
    width, height = size
    assert len(encode_frame(png_image(), width=width, height=height)) == width * height // 2


def test_image_processing_setting() -> None:
    environ = {
        "NEXTCLOUD_URL": "https://cloud.example.test",
        "NEXTCLOUD_USERNAME": "frame-reader",
        "NEXTCLOUD_APP_PASSWORD": "app-password",
        "NEXTCLOUD_TAG": "Frame",
        "DEVICE_KEY_HASHES": SETTINGS.device_key_hashes[0],
    }
    assert Settings.from_env(environ).image_processing == "auto"
    assert Settings.from_env({**environ, "IMAGE_PROCESSING": "Classic"}).image_processing == "classic"
    with pytest.raises(ConfigurationError):
        Settings.from_env({**environ, "IMAGE_PROCESSING": "best"})
