# wifi_usb_stick

File manager for the SD card in the browser (menu item *WiFi Files*).

`wifi_usb_stick_init()` mounts the card, starts WiFi through `wifi_manager`
(saved network, otherwise the hotspot) and a web server on port 80.
`wifi_usb_stick_deinit()` stops all three.

## Page

`www/files.html` is one self-contained file (HTML, CSS and JavaScript, no
external resources, so it also works on the hotspot without internet). It
is embedded in the firmware with `EMBED_TXTFILES`; edit the file and
rebuild.

Features: folder navigation with breadcrumbs and the browser's back
button, sorting and filtering, upload by button or drag and drop with
progress and cancel, new folder, rename, delete (folders recursively),
download, opening images / text / PDF / audio / video in the browser, free
space display.

## HTTP interface

All requests need the web login (user `josho`, hotspot password). Paths
are relative to the card root, percent-encoded UTF-8. Requests that change
the card are `POST` and must carry the header `X-Josho: 1`; this keeps
other web pages from using the browser's saved login.

| Request | Purpose |
|---|---|
| `GET /files` | the page |
| `GET /api/info` | `{mounted, ro, fs, total, free}` |
| `GET /api/list?dir=/a` | `{items:[{n: name, d: 1 for folders, s: size, t: mtime}]}` |
| `POST /api/upload?path=/a/b&mtime=N` | body = file content; `mtime` (Unix seconds) is optional |
| `POST /api/mkdir?path=/a/b` | |
| `POST /api/rename?from=/a&to=/b` | fails with 409 if the target exists |
| `POST /api/delete?path=/a` | file or folder with its content |
| `GET /file/a/b` | download; `?view=1` shows known safe types in the browser |

Errors come back as plain text with a 4xx / 5xx status.

## Limits

- One request at a time; the page uploads files one after another.
- File sizes are 32 bit here: files of 4 GB and more are listed and
  downloaded with a wrong size.
- A failed or cancelled upload removes the partial file.
