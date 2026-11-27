# FoxSearch 
### A real 3DS browser with a JavaScript engine

FoxSearch is a homebrew browser for the Nintendo 3DS featuring:
- **QuickJS** — a full ES2020 JavaScript engine (by Fabrice Bellard)
- **HTTP/HTTPS** fetching via libctru's httpc service (redirects followed; TLS certificates are *not* verified, see Security)
- **HTML parser** that extracts text, links, and `<script>` tags
- **JS Console** — type and run JavaScript on any page
- **Bookmarks** saved to SD card (`/3ds/FoxSearch/bookmarks.txt`)
- **History** with back/forward navigation
- **Dual-screen UI** — content on top, controls + links on bottom

---

## Building

### Prerequisites
- devkitPro with `3ds-dev` and `3ds-citro2d` installed
- git, gcc, g++, make

### Steps

```bash
# QuickJS is already vendored in source/quickjs. If you removed it:
./setup.sh            # (or: make setup) clones it again; safe to re-run

make                  # builds FoxSearch.3dsx
make cia              # additionally packs a CIA (needs the cia_assets/ tooling)
```

`make` compiles only the QuickJS core (`quickjs-libc.c` is intentionally left
out: it needs termios/sockets/processes that don't exist on the 3DS).
`make cia` needs `cia_assets/` (`gen_assets.py`, `build_cia.sh`, ...), which is
not part of this source tree; without it the build fails with a clear message.

### CI
`.github/workflows/build.yml` builds the `.3dsx` (and the CIA when `cia_assets/`
exists) inside the official `devkitpro/devkitarm` image on every push/PR and
uploads it as an artifact; pushing a `v*` tag also creates a GitHub release.

### New 3DS
One binary runs on both models. On a New 3DS it is detected at startup: the CPU
is switched to 804 MHz, the JS worker runs on the extra core with a 32MB heap,
and the page download cap rises from 512KB to 2MB.

### Install
Copy `FoxSearch.3dsx` to `/3ds/` on your SD card (Homebrew Launcher), or
`FoxSearch.cia` and install it with FBI.

---

## Controls

| Button | Action |
|--------|--------|
| A | Enter URL / follow selected link |
| B | Back / cancel |
| L | Forward |
| R | Tap: reload. Hold + UP/DOWN: fast scroll |
| Y | Bookmark current page |
| X | History |
| SELECT | JS Console |
| UP/DOWN | Scroll page |
| D-Left/Right | Select link |
| START | Home screen (quit from the home screen) |
| UP/DOWN (home) | Select a quick link, A opens it |

---

## JavaScript Support

FoxSearch includes **QuickJS**, a complete ES2020 interpreter. It runs page
scripts automatically after load, and you can open the JS Console (SELECT) to
run arbitrary JavaScript on any page.

**Available browser APIs:**
- `console.log/warn/error/info`
- `document.title`, `document.URL`
- `document.getElementById/querySelector/querySelectorAll`
- `document.createElement`, `document.addEventListener` (stub)
- `alert()`, `confirm()` (confirm always returns false)
- `fetch(url)` — synchronous under the hood, returns a Promise resolving to
  `{status, ok, url, text(), json()}`; promise callbacks run after each script
- `performance.now()`
- `setTimeout/clearTimeout` (stubs — no event loop on 3DS)
- `navigator.userAgent/platform/language/onLine`
- `window.location.href/hostname/protocol/pathname`

Each page gets a fresh JS context (so `let`/`const` names don't clash between
pages). Only inline classic scripts run (`src=`, JSON/templates and modules are
skipped). **Limits:** 8MB JS heap, scripts are aborted after 3 seconds.

Most simple scripts work. React/Vue/Angular will not — they require a real
DOM and event loop. Wikipedia's reader mode, basic news sites, and text-only
pages work well.

---

## Architecture

```
source/
  main.c          UI, input, state machine
  browser.c/h     Page loading (blocking fetch), HTML stripper, history, renderer
  js_engine.c/h   QuickJS wrapper + browser DOM stubs (runs on a worker thread)
  net.c/h         Low-level httpc helpers, redirect handling
  url.c/h         URL resolution (host-testable, no 3DS dependencies)
  bookmarks.c/h   Bookmark persistence (SD card)
  html.c/h        Standalone HTML utilities (not used by the main page path)
  quickjs/        QuickJS core (vendored; see Building above)
```

---

## Security note

HTTPS requests use `SSLCOPT_DisableVerify`: the connection is encrypted but the
server certificate is **not** validated (the 3DS has no usable CA store here),
so it does not protect against an active man-in-the-middle. Don't enter
passwords or other secrets into pages loaded with this browser.
