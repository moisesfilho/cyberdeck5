#!/usr/bin/env python3
"""Structural contract of the ESP portal HTTP adapter.

The adapter cannot be linked on the host (esp_http_server, esp_timer, LWIP
sockets, FreeRTOS). Its decisions live in host-covered pure TUs
(cyberdeck_portal_policy/_fat/_upload/_names/_mdelete); this contract pins what
only the glue can get wrong and what the SD fence depends on:

* every route is served only to a LAN peer and only while the portal grant is
  authorized (the SD is fenced exactly when this is false);
* every content route requires the session cookie, and the two mutating routes
  also require the CSRF token, both compared in constant time;
* upload never overwrites (409), never publishes without the full body and the
  SHA-256 (422/400), and enforces the FAT file ceiling from the pure module;
* stop() wipes every secret it holds.
"""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
HTTP = ROOT / "components/cyberdeck/src/apps/portal/cyberdeck_portal_http.cpp"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def body(source: str, marker: str) -> str:
    start = source.find(marker)
    require(start >= 0, f"missing {marker}")
    opening = source.find("{", start)
    require(opening >= 0, f"missing body for {marker}")
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening : index + 1]
    raise AssertionError(f"unterminated body for {marker}")


def main() -> int:
    source = HTTP.read_text(encoding="utf-8")

    # --- fence: LAN peer + live grant on every route --------------------
    local_and_live = body(source, "bool local_and_live(httpd_req_t *request) {")
    require(
        "socket_is_local_peer(" in local_and_live,
        "the portal must refuse peers outside the LAN allowlist",
    )
    require(
        "portal_grant_authorized(s_grant)" in local_and_live,
        "the portal must serve only while its exclusive SD grant is authorized",
    )
    require(
        '"403 Forbidden"' in local_and_live
        and '"503 Service Unavailable"' in local_and_live,
        "a refused peer or a closed portal must answer explicitly",
    )

    page = body(source, "esp_err_t page(httpd_req_t *request) {")
    require(
        "local_and_live(request)" in page, "the page must apply the LAN/grant fence"
    )
    login = body(source, "esp_err_t login(httpd_req_t *request) {")
    require("local_and_live(request)" in login, "login must apply the LAN/grant fence")

    authorized = body(source, "bool authorized(httpd_req_t *request) {")
    require(
        "local_and_live(request)" in authorized,
        "session authorization must extend the LAN/grant fence",
    )
    require(
        '"401 Unauthorized"' in authorized,
        "a missing or stale session must be rejected",
    )
    require(
        "equal_constant(" in authorized,
        "the session token must be compared in constant time",
    )
    require(
        "s_session_expires_us" in authorized,
        "the session must expire, not only be cleared on stop",
    )

    # --- session + CSRF on the content routes ---------------------------
    for handler in (
        "esp_err_t list(",
        "esp_err_t download(",
        "esp_err_t mkdir_handler(",
        "esp_err_t upload_file(",
    ):
        block = body(source, handler)
        require(
            block.lstrip().startswith("{")
            and block.lstrip()[1:].lstrip().startswith("if (!authorized(request))"),
            f"{handler} must reject before doing any work",
        )

    for handler in ("esp_err_t mkdir_handler(", "esp_err_t upload_file("):
        block = body(source, handler)
        require(
            "X-Portal-CSRF" in block and "equal_constant(" in block,
            f"{handler} must require the CSRF token, compared in constant time",
        )

    # --- no overwrite, verified upload, bounded body --------------------
    upload = body(source, "esp_err_t upload_file(httpd_req_t *request) {")
    require(
        "upload::k_max_fat_file_size" in upload,
        "the upload must enforce the FAT size ceiling from the pure module",
    )
    require("X-Portal-SHA256" in upload, "the upload must require the client digest")
    require('"409 Conflict"' in upload, "an existing file must never be overwritten")
    require(
        '"422 Unprocessable Entity"' in upload, "a digest mismatch must be reported"
    )
    require(
        "outcome.published" in upload and "ctx.remaining == 0" in upload,
        "a file must be published only after the whole body and the digest were verified",
    )
    require('"201 Created"' in upload, "a verified upload must answer 201")

    mkdir = body(source, "esp_err_t mkdir_handler(httpd_req_t *request) {")
    require(
        '"409 Conflict"' in mkdir,
        "an existing directory must answer 409, never overwrite",
    )
    require(
        "path.back() == '/'" in mkdir,
        "a directory path must not rely on a trailing slash",
    )

    # --- routes are the documented set ---------------------------------
    routes = body(source, "const httpd_uri_t routes[] = {")
    expected = {
        ("/portal", "HTTP_GET"),
        ("/portal/login", "HTTP_POST"),
        ("/portal/list", "HTTP_GET"),
        ("/portal/download", "HTTP_POST"),
        ("/portal/upload", "HTTP_POST"),
        ("/portal/mkdir", "HTTP_POST"),
    }
    found = set()
    for line in routes.splitlines():
        line = line.strip()
        if not line.startswith("{.uri ="):
            continue
        uri = line.split('.uri = "', 1)[1].split('"', 1)[0]
        method = line.split(".method = ", 1)[1].split(",", 1)[0]
        found.add((uri, method))
    require(found == expected, f"unexpected route set: {sorted(found)}")
    start_block = body(
        source,
        "esp_err_t start(cyberdeck_sd_io::portal_grant &&grant, char *code, std::size_t capacity) {",
    )
    require(
        "max_uri_handlers" in start_block,
        "the server must size its handler table from the declared routes",
    )
    declared = int(start_block.split("max_uri_handlers = ", 1)[1].split(";", 1)[0])
    require(
        declared >= len(expected), "the handler table must fit every declared route"
    )

    # --- a closed portal holds no secret -------------------------------
    stop = body(source, "esp_err_t stop() {")
    for secret in ("s_session", "s_csrf", "s_credential"):
        require(
            f"memset({secret}" in stop or f"{secret} = {{}}" in stop,
            f"stop() must wipe {secret}",
        )
    require("s_session_active = false" in stop, "stop() must end the session")
    require(
        "revoke_and_drain(" in stop,
        "stopping the portal must revoke the grant through the drain, not just release it",
    )

    print("PASS: portal HTTP adapter contract")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
