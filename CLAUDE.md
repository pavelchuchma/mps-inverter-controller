# Project Notes

## Language and code style

- English for source comments, identifiers, log messages, commit messages and
  documentation in the repo. UI-facing strings (`data/`, LCD) are Czech.
- Comments are clear, concise and actionable. Keep line wrapping and style consistent
  with the surrounding file.
- When moving code, do not leave a comment at the place it was moved from.
- Prefer simplicity over abstraction.
- Keep HTTP handlers (`esp_webserver.cpp`, synchronous `WebServer`) short and
  non-blocking: they run in the main loop.

## Commit messages

- A commit that belongs to a todo in `doc/todo/` starts with `todo-<number>: `, the
  number as in the file name, e.g. `todo-011: Read per-cell voltages from the console`
  for `doc/todo/011-battery-cell-snapshots.md`. This covers code, doc and plan updates
  of that todo alike.
- Commits not tied to a todo have no prefix.

## Credentials / secrets

`include/credentials.h` holds real secrets and is git-ignored — never commit it.
After a fresh clone, create it from the tracked template and enable the safety hook:

```
cp include/credentials.h.example include/credentials.h   # then fill in real values
git config core.hooksPath .githooks                       # blocks committing credentials.h
```

The `.githooks/pre-commit` hook refuses any commit that stages `include/credentials.h`
(even via `git add -f`).

## Grafana dashboard

`grafana/chajda.json` is a copy of the running dashboard, which Grafana serves from its
own database. Change it through that file, never by patching the running dashboard over
the API alone: export, edit, review the diff, push with `overwrite: false`, re-export.
Commands and the reasoning are in `grafana/README.md` ("Which way to edit").

## Uploading web files to ESP32 LittleFS

`pio remote run -t uploadfs` fails (partition table not found on remote agent).
ArduinoOTA doesn't work over WireGuard tunnel (UDP port 3232 not reachable).

**Working method:** HTTP upload endpoint at `/upload` (implemented in `esp_webserver.cpp`).

Upload all web files via curl (one `-F` per file in `data/`):
```
cd data && curl $(for f in *; do printf -- '-F file=@%s;filename=%s ' "$f" "$f"; done) http://10.200.0.30/upload
```

**Firmware** is uploaded via `platformio remote run -t upload` (serial, works fine).

Only re-upload web files when `data/` contents change. Firmware-only changes (C++ code) don't require FS re-upload.
