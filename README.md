# noteSS

**Current version:** 1.1.0

Capturing a thought shouldn't mean opening a browser tab or booting an Electron
shell. noteSS is a lightweight [Memos](https://www.usememos.com/) desktop
client — a GTK4 Memos API v1 client for quick capture notes on Linux, built as
a pure C libcurl note app and a non-Electron Memos client. Type, press
`Ctrl+Enter`, the window closes: the note is already in Memos.

<img width="1920" height="1080" alt="noteSS desktop application window for quickly capturing a Memos note" src="https://github.com/user-attachments/assets/f330ad81-3143-4b22-b517-b5e7d67c784c" />

## Why not Electron / Tauri / a browser tab?

Electron and Tauri Memos clients bundle an entire webview runtime, and a
browser tab costs hundreds of megabytes of RAM before you can type a word.
noteSS is plain C11 + GTK4 + libcurl with no JSON library and no bundled
Chromium, so it starts instantly, stays tiny, and keeps working offline
through its local cache.

## Key Features

- Minimal GTK 4 window with autofocus: `Ctrl+Enter` sends, `Escape` closes.
- Non-blocking UI — the HTTP POST runs in a background `pthread`, updates come
  back via `g_idle_add`.
- Offline cache under `$XDG_CACHE_HOME/noteSS`, uploaded oldest-first on the
  next start.
- XDG config with `chmod 600` and a friendly first-run setup window; manual
  JSON escaping, zero extra dependencies.

## Quick Start

```sh
git clone https://github.com/Traliran/notess
cd notess
make
./notess
```

Optional install: `sudo make install` (→ `/usr/local/bin/notess`). Dependencies
and the raw `gcc` one-liner are in [Build & Run](#build--run) below.

## Features

- Minimal GTK 4 window (fixed size), autofocus on start.
- `Ctrl+Enter` sends, `Escape` closes.
- Non-blocking UI: HTTP POST runs in a background `pthread`, UI updates via `g_idle_add`.
- Offline cache: failed notes are stored under `$XDG_CACHE_HOME/noteSS`
  (fallback `~/.cache/noteSS`, `chmod 600`) and uploaded in the background
  on the next start; each uploaded note is deleted from the cache.
- XDG config with `chmod 600`; friendly GTK setup window on first run.
- Manual safe JSON escaping (`"`, `\`, newlines, control chars) — no extra deps.

---

## Contributing

Contributions are welcome. This repository does not include harness-specific folders.

### AI-Assisted Contributions

AI assistance is accepted only when you use the `TSkRun` skill from [https://github.com/Traliran/tskrun](https://github.com/Traliran/tskrun). Changes made with AI without following `TSkRun` will not be accepted.

In the pull request description, the **very first line** (right after the title/heading) must state that the patch was made with AI, followed by the `TSkRun` task report(s) (each strictly under 1000 tokens).

### Human Contributions

If a human wrote the patch, state that on the **first line after the heading** in the pull request description, followed by a description from the human author. There are no strict formatting rules for human-authored patches.

---

## Dependencies

| Distro | Command |
|---|---|
| Arch Linux | `sudo pacman -S gtk4 curl base-devel pkgconf` |
| Ubuntu / Debian | `sudo apt install libgtk-4-dev libcurl4-openssl-dev build-essential pkgconf` |
| Fedora | `sudo dnf install gtk4-devel libcurl-devel gcc make pkgconf-pkg-config` |

## Build & Run

```sh
git clone https://github.com/Traliran/notess
cd notess
make
./notess
```

One-liner (same as the `Makefile` does):

```sh
gcc main.c cache.c -o notess $(pkg-config --cflags --libs gtk4 libcurl) -lpthread
```

Optional system install:

```sh
sudo make install   # installs to /usr/local/bin/notess
```

## Configuration

On first start (missing or incomplete config) noteSS opens a setup window.
Enter the values, they are saved automatically with mode `600`.

Config path (XDG standard):

- `$XDG_CONFIG_HOME/noteSS/config.conf`, fallback to `~/.config/noteSS/config.conf`

Format — plain `key=value`:

```ini
# noteSS config (chmod 600, keep it secret)
memos_url=https://memos.example.com
access_token=memos_pat_xxx
```

- `memos_url` — base URL of your Memos instance, no trailing slash needed.
- `access_token` — Memos access token (Memos → Settings → API / Access Tokens).

Requests go to `POST {memos_url}/api/v1/memos` with headers:

- `Content-Type: application/json`
- `Authorization: Bearer {access_token}`

Body: `{"content": "your text"}`.

## Usage

1. Run `./notess` (bind it to a global hotkey in your WM/DE for quick capture).
2. Type the note.
3. `Ctrl+Enter` or click **Send** — success closes the window silently.
4. On network/server error the note is saved to the local cache and an info
   dialog shows the pending count; the app closes and cached notes are
   uploaded in the background on the next start.
5. If even the local save fails, a message dialog shows the libcurl or server error text.

## Offline cache

Cache path (XDG standard):

- `$XDG_CACHE_HOME/noteSS`, fallback to `~/.cache/noteSS`

Each unsent note is one plain-text file (`note-<epoch>-<pid>-<counter>.txt`,
mode `600`). On every start noteSS uploads cached notes oldest-first in a
background thread, and again right after the next successful send (the app
would otherwise quit before the background upload finishes); each note that
gets HTTP `200`/`201` is deleted from the cache, the rest stay for the next
launch. No extra configuration needed.

## Project layout

- `main.c` — app (config, UI, JSON, curl thread).
- `cache.c` / `cache.h` — offline cache (local save, background upload, cleanup).
- `Makefile` — `make`, `make clean`, `make install`.
- `LICENSE` — GNU GPLv3 license text.
- `README.md` — this file.

## License

GNU General Public License v3.0 or later (GPL-3.0-or-later).
See `LICENSE` for the full text. Contributions welcome.

---

### Where to get a Memos token:

  > <img width="1166" height="619" alt="Memos settings screen showing how to create an API access token" src="https://github.com/user-attachments/assets/751a1aa8-ae7b-4b47-80a1-1bb7e549246f" />

