from __future__ import annotations

import posixpath
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from urllib.parse import quote, unquote, urlsplit

import httpx

from server.config import Settings


DAV = "DAV:"
OC = "http://owncloud.org/ns"
IMAGE_MIME_TYPES = {
    "image/bmp",
    "image/gif",
    "image/jpeg",
    "image/png",
    "image/tiff",
    "image/webp",
}


class NextcloudError(RuntimeError):
    pass


@dataclass(frozen=True)
class TaggedImage:
    url: str
    mime_type: str
    size: int | None


class NextcloudClient:
    def __init__(self, settings: Settings, client: httpx.Client | None = None):
        self.settings = settings
        parsed = urlsplit(settings.nextcloud_url)
        self.origin = f"{parsed.scheme}://{parsed.netloc}"
        self.dav_base = f"{settings.nextcloud_url}/remote.php/dav"
        self.file_root_path = (
            f"{parsed.path.rstrip('/')}/remote.php/dav/files/"
            f"{quote(settings.nextcloud_username, safe='')}"
        )
        self._owns_client = client is None
        self.client = client or httpx.Client(
            auth=(settings.nextcloud_username, settings.nextcloud_app_password),
            timeout=httpx.Timeout(settings.timeout_seconds),
            follow_redirects=False,
            verify=True,
        )

    def __enter__(self) -> NextcloudClient:
        return self

    def __exit__(self, *_: object) -> None:
        if self._owns_client:
            self.client.close()

    def find_tag_id(self, tag_name: str) -> str | None:
        body = (
            '<d:propfind xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">'
            "<d:prop><oc:id/><oc:display-name/></d:prop></d:propfind>"
        )
        content = self._request(
            "PROPFIND",
            f"{self.dav_base}/systemtags/",
            content=body,
            headers={"Depth": "1", "Content-Type": "application/xml"},
            accepted_statuses={207},
            max_bytes=self.settings.max_report_bytes,
        )
        root = _parse_xml(content)
        for response in root.findall(f"{{{DAV}}}response"):
            href = response.findtext(f"{{{DAV}}}href") or ""
            if urlsplit(href).path.rstrip("/") == f"{urlsplit(self.dav_base).path}/systemtags":
                continue
            properties = _response_properties(response)
            name = properties.findtext(f"{{{OC}}}display-name")
            tag_id = properties.findtext(f"{{{OC}}}id")
            if name == tag_name and tag_id and tag_id.isdecimal():
                return tag_id
        return None

    def list_tagged_images(self, tag_id: str, tag_name: str) -> list[TaggedImage]:
        if not tag_id.isdecimal():
            raise NextcloudError("Invalid system tag identifier")
        body = (
            '<oc:filter-files xmlns:d="DAV:" xmlns:oc="http://owncloud.org/ns">'
            "<d:prop><d:getcontenttype/><d:getcontentlength/><d:resourcetype/>"
            "<oc:tags/></d:prop><oc:filter-rules>"
            f"<oc:systemtag>{tag_id}</oc:systemtag>"
            "</oc:filter-rules></oc:filter-files>"
        )
        content = self._request(
            "REPORT",
            f"{self.origin}{self.file_root_path}/",
            content=body,
            headers={"Depth": "infinity", "Content-Type": "application/xml"},
            accepted_statuses={207},
            max_bytes=self.settings.max_report_bytes,
        )
        root = _parse_xml(content)
        images: list[TaggedImage] = []
        seen: set[str] = set()
        for response in root.findall(f"{{{DAV}}}response"):
            properties = _response_properties(response)
            tags_element = properties.find(f"{{{OC}}}tags")
            if tags_element is None:
                raise NextcloudError("Tagged REPORT response omitted tag properties")
            tags = {tag.text for tag in tags_element.findall(f"{{{OC}}}tag") if tag.text}
            if tag_name not in tags:
                continue

            mime_type = (properties.findtext(f"{{{DAV}}}getcontenttype") or "").split(";", 1)[0].lower()
            if mime_type not in IMAGE_MIME_TYPES:
                continue
            resource_type = properties.find(f"{{{DAV}}}resourcetype")
            if resource_type is not None and resource_type.find(f"{{{DAV}}}collection") is not None:
                continue

            href_element = response.find(f"{{{DAV}}}href")
            if href_element is None or not href_element.text:
                raise NextcloudError("Tagged REPORT response omitted a resource URL")
            url = self._safe_file_url(href_element.text)
            if url is None or url in seen:
                continue
            seen.add(url)

            raw_size = properties.findtext(f"{{{DAV}}}getcontentlength")
            try:
                size = int(raw_size) if raw_size is not None else None
            except ValueError:
                continue
            if size is not None and size <= 0:
                continue
            if size is not None and size > self.settings.max_image_bytes:
                continue
            images.append(TaggedImage(url=url, mime_type=mime_type, size=size))
        return images

    def download_image(self, image: TaggedImage) -> bytes:
        return self._request(
            "GET",
            image.url,
            accepted_statuses={200},
            max_bytes=self.settings.max_image_bytes,
        )

    def _safe_file_url(self, href: str) -> str | None:
        parsed = urlsplit(href)
        if parsed.query or parsed.fragment or parsed.username or parsed.password:
            return None
        if parsed.scheme or parsed.netloc:
            if f"{parsed.scheme}://{parsed.netloc}" != self.origin:
                return None
        decoded_path = unquote(parsed.path)
        normalized_root = posixpath.normpath(unquote(self.file_root_path))
        normalized_path = posixpath.normpath(decoded_path)
        if not normalized_path.startswith(normalized_root + "/"):
            return None
        if any(part in {".", ".."} for part in decoded_path.split("/")):
            return None
        return f"{self.origin}{parsed.path}"

    def _request(
        self,
        method: str,
        url: str,
        *,
        content: str | None = None,
        headers: dict[str, str] | None = None,
        accepted_statuses: set[int],
        max_bytes: int,
    ) -> bytes:
        try:
            with self.client.stream(method, url, content=content, headers=headers) as response:
                if response.status_code not in accepted_statuses:
                    raise NextcloudError(f"Unexpected Nextcloud status {response.status_code}")
                content_length = response.headers.get("Content-Length")
                if content_length:
                    try:
                        if int(content_length) > max_bytes:
                            raise NextcloudError("Nextcloud response exceeded the configured size limit")
                    except ValueError as exc:
                        raise NextcloudError("Invalid Nextcloud response size") from exc
                data = bytearray()
                for chunk in response.iter_bytes():
                    if len(data) + len(chunk) > max_bytes:
                        raise NextcloudError("Nextcloud response exceeded the configured size limit")
                    data.extend(chunk)
                return bytes(data)
        except NextcloudError:
            raise
        except httpx.HTTPError as exc:
            raise NextcloudError("Nextcloud request failed") from exc


def _parse_xml(content: bytes) -> ET.Element:
    if b"<!DOCTYPE" in content.upper() or b"<!ENTITY" in content.upper():
        raise NextcloudError("Nextcloud returned unsafe XML")
    try:
        return ET.fromstring(content)
    except ET.ParseError as exc:
        raise NextcloudError("Nextcloud returned invalid XML") from exc


def _response_properties(response: ET.Element) -> ET.Element:
    for propstat in response.findall(f"{{{DAV}}}propstat"):
        status = propstat.findtext(f"{{{DAV}}}status") or ""
        if status.endswith(" 200 OK"):
            properties = propstat.find(f"{{{DAV}}}prop")
            if properties is not None:
                return properties
    raise NextcloudError("Nextcloud response omitted requested properties")