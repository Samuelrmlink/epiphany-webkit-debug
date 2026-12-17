# epiphany-webkit-debug — WebKit remote-inspector monitor

`epiphany-webkit-debug` is a small Linux daemon (C, GLib/libsoup) that attaches to the **WebKit remote
inspector** of one or more WPE/WebKitGTK targets with remote debugging enabled (`WEBKIT_INSPECTOR_SERVER`)
and records, over long periods:

* **memory** by category (JavaScript heap, JIT, images, layers, page, other) every 500 ms
* **CPU** usage, total and per thread, every 500 ms
* **garbage collections** (full/partial, duration), **memory-pressure** events
* **main-thread latency** (round trip of a no-op `Runtime.evaluate`) and **stalls**
* **WebSocket** activity (frames/s and bytes/s per direction; optionally every frame/payload)
* HTTP requests, **console** messages, navigations / web-process swaps
* on-demand **GC** and **JavaScriptCore heap snapshots** (with a top-classes summary)

It reconnects automatically when the device, the web process or the network goes away, writes
**one NDJSON file per session** (a new session starts on every (re)attach), and serves a **web
UI** with live and historical, zoomable charts on a non-standard port (default **9480**). The UI
receives live updates over a WebSocket.

It talks the same protocol Epiphany uses for `inspector://<ip>:9222`, so no change on the
device is required.

---

## Build

**Ubuntu 22.04 / 24.04+**

```sh
sudo apt-get update
sudo apt-get install -y gcc cmake ninja-build pkg-config libglib2.0-dev libsoup-3.0-dev libjson-glib-dev
cmake -S . -B build -G Ninja
ninja -C build
ninja -C build test             # unit tests (wire framing, parsing)
```

**Ubuntu 20.04 LTS**

```sh
sudo apt-get update
sudo apt-get install -y gcc cmake ninja-build pkg-config libglib2.0-dev libsoup2.4-dev libjson-glib-dev
cmake -S . -B build -G Ninja
ninja -C build
ninja -C build test             # unit tests (wire framing, parsing)
```

**Rocky Linux / RHEL 10**

```sh
sudo dnf install gcc cmake ninja-build pkgconf-pkg-config glib2-devel libsoup3-devel json-glib-devel
cmake -S . -B build -G Ninja
ninja -C build
ninja -C build test             # unit tests (wire framing, parsing)
```

The web UI (including the vendored [uPlot](https://github.com/leeoniya/uPlot) chart library,
MIT) is compiled into the binary, so it needs no internet access.

## Run

```sh
# one device
./build/epiphany-webkit-debug --device 192.168.1.50

# several devices, named, with a non-default inspector port
./build/epiphany-webkit-debug -d dev1=192.168.1.50 -d dev2=192.168.1.51:9333 --http-port 9480

# then open  http://<this-host>:9480/
```

Devices can also be added, edited, paused and removed **at runtime** from the web UI (or
the REST API). Those are persisted in `<data-dir>/devices.json` and restored on restart.

### Options

| option | default | |
|---|---|---|
| `-d, --device [NAME=]HOST[:PORT]` | – | device to monitor (repeatable); port defaults to 9222 |
| `-c, --config FILE` | `/etc/epiphany-webkit-debug/epiphany-webkit-debug.conf` if present | config file (see `dist/epiphany-webkit-debug.conf`) |
| `-p, --http-port PORT` | 9480 | web UI / API / WebSocket port |
| `-b, --bind ADDR` | 0.0.0.0 | listen address (`::` for dual stack) |
| `-D, --data-dir DIR` | `$STATE_DIRECTORY`, `/var/lib/epiphany-webkit-debug` as root, else `./data` | where sessions are written |
| `-m, --target-match STR` | all | only attach to WebPage targets whose name/URL contains STR |
| `--no-network` | network on | disable the Network domain (no WebSocket/HTTP data) |
| `--ws-frames` | off | one record per WebSocket frame instead of 1 s aggregates |
| `--record-payloads` | off | also store WebSocket payloads (≤1 MB each; implies `--ws-frames`) |
| `--script-profiler` | off | JS busy-time per second via ScriptProfiler |
| `--ping-interval S` | 2 | main-thread latency ping (0 = off) |
| `--stall-timeout S` | 10 | unanswered ping ⇒ `stall` event; no data at all for 3× ⇒ reconnect |
| `--max-backoff S` | 30 | reconnect backoff ceiling (1, 2, 4 … S seconds) |
| `--connect-timeout S` | 10 | TCP connect + handshake timeout |
| `--retention-days N` | 0 (keep) | delete finished sessions older than N days |
| `--cache-mb MB` | 256 | memory budget for sessions loaded to draw charts (least recently viewed are dropped) |
| `--no-auto-record` | auto-record on | don't record every device on start; each keeps its last Record/Pause state |
| `--auto-resume MIN` | 0 (never) | after a Pause, resume recording automatically after MIN minutes |
| `--start-paused` | off | start with all devices paused (one-off) |
| `--auth-token T` | none | require `?token=T` (sets a cookie) or `Authorization: Bearer T` |
| `--web-dir DIR` | bundled | serve the web UI from DIR (missing files fall back to the copy in the binary) |
| `--daemonize`, `--pidfile F` | off | classic double-fork daemon (logs to syslog) |
| `-l, --log-level` | message | error, warning, message, info, debug |

Signals: `SIGTERM`/`SIGINT` close all sessions cleanly; `SIGHUP` re-reads the `[device:*]`
sections of the config file (added devices start, removed ones stop, changed ones restart);
`SIGUSR1` pauses all devices, or resumes them if they are all paused;
`SIGUSR2` **reloads** the daemon: it releases every inspector, re-execs the binary (so a
replaced program is picked up), and recording starts again. The same reload is
**Reload** in the UI and `POST /api/reload`.

## Install as a service

```sh
./install.sh              # build, install to /usr/local, create the epiphany-webkit-debug user, register the
                          # service, enable it at boot, start it and open the port in firewalld/ufw
./uninstall.sh            # stop + disable + unregister the service and remove the program;
                          # keeps /etc/epiphany-webkit-debug/epiphany-webkit-debug.conf, /var/lib/epiphany-webkit-debug and the epiphany-webkit-debug user
./uninstall.sh --purge    # ...and delete the config, all recorded sessions and the user
```

Run them as your normal user; they build unprivileged and use `sudo` for the rest.
`install.sh` uses systemd when it is running, otherwise SysV (`chkconfig` or `update-rc.d`). Re-running it upgrades in
place: the service is stopped, replaced and restarted, and the config and data are kept. Options:
`--prefix DIR`, `--init systemd|sysv`, `--no-enable`, `--no-start`, `--no-firewall`, `--no-build`;
both scripts take `--dry-run` to print what they would do. `uninstall.sh` only closes a firewall port
that `install.sh` opened.

### Building a `.deb` package (Ubuntu 20.04 / 22.04 / 24.04+)

```sh
sudo apt-get install -y dpkg-dev file   # in addition to the build dependencies above
cmake -S . -B build-deb -G Ninja -DCMAKE_INSTALL_PREFIX=/usr
ninja -C build-deb
(cd build-deb && cpack -G DEB)
sudo apt-get install ./build-deb/epiphany-webkit-debug_*.deb
```

On install, the package creates the `epiphany-webkit-debug` user and `/var/lib/epiphany-webkit-debug`,
installs the systemd unit in `/usr/lib/systemd/system`, and enables/starts the service. If `ufw` is
enabled, allow the port with `sudo ufw allow 9480/tcp`. Remove with `sudo apt-get remove epiphany-webkit-debug`
(keeps config and data) or `sudo apt-get purge epiphany-webkit-debug` (deletes config, data and user).

To build a self-contained offline bundle (`.deb` + all transitive runtime dependency `.deb`s + an
offline `install.sh`) for Ubuntu 20.04 (or `22.04` / `24.04`) using `podman` or `docker`:

```sh
./dist/build-deb-bundle.sh --ubuntu 20.04   # outputs ./build-ubuntu-20.04-deb/
```

Copy the resulting directory to the target Ubuntu machine and run `./install.sh` (works without
internet access).

### Manual equivalent

```sh
sudo cmake --install build      # /usr/local/bin/epiphany-webkit-debug, /etc/epiphany-webkit-debug/epiphany-webkit-debug.conf (kept if it exists),
                                # /etc/systemd/system/epiphany-webkit-debug.service, /etc/init.d/epiphany-webkit-debug (or /etc/rc.d/init.d/...),
                                # /etc/sysusers.d/epiphany-webkit-debug.conf
sudo systemd-sysusers           # creates the 'epiphany-webkit-debug' system user
sudoedit /etc/epiphany-webkit-debug/epiphany-webkit-debug.conf   # add [device:NAME] sections
sudo systemctl daemon-reload
sudo systemctl enable --now epiphany-webkit-debug
# Firewall (ufw on Ubuntu, firewalld on Rocky/RHEL):
sudo ufw allow 9480/tcp
# or: sudo firewall-cmd --permanent --add-port=9480/tcp && sudo firewall-cmd --reload
journalctl -u epiphany-webkit-debug -f
```

`systemctl reload epiphany-webkit-debug` sends SIGUSR2 (pause inspectors, re-exec). `kill -HUP` still re-reads device sections only. Data goes to `/var/lib/epiphany-webkit-debug`.

**SysV init** (for systems without systemd): `/etc/init.d/epiphany-webkit-debug {start|stop|restart|reload|status|pause}`
(or `/etc/rc.d/init.d/epiphany-webkit-debug` on RHEL/Rocky).
It runs `epiphany-webkit-debug --daemonize` as user `epiphany-webkit-debug` (pidfile `/run/epiphany-webkit-debug/epiphany-webkit-debug.pid`, data
`/var/lib/epiphany-webkit-debug`). Extra options go in `OPTIONS` in `/etc/default/epiphany-webkit-debug`
(or `/etc/sysconfig/epiphany-webkit-debug`). Enable it with `update-rc.d epiphany-webkit-debug defaults`
(or `chkconfig --add epiphany-webkit-debug`).

## Using it alongside Epiphany

The device's inspector server accepts **one client at a time**. While epiphany-webkit-debug is attached,
Epiphany can't attach. On older WebKit a second client silently takes over from the first; on
recent WebKit it is refused. To use Epiphany:

1. press **Pause** on the device in the UI (or `POST /api/devices/NAME/pause`, or `kill -USR1`).
   epiphany-webkit-debug ends the session and closes its connection;
2. use Epiphany with `inspector://IP:9222`, then close the inspector window;
3. press **● Record**. A new session starts.

With `auto-resume=MIN` (globally or per device), a Pause ends by itself after MIN minutes, so
recording can't be left off by accident. `POST /api/devices/NAME/pause` with `{"minutes": N}`
pauses for N minutes (0 = until resumed) regardless of that setting.

### Recording without the browser

Recording runs in the daemon and writes to disk whether or not any browser is connected; the web
UI only views it. By default (`auto-record=true`) every device is recorded whenever the daemon
runs. With `auto-record=false`, each device keeps the Record/Pause state you last chose, across
daemon restarts (stored in `<data-dir>/recording.json`). A device added that way starts out
not recording until you press **● Record**.

If epiphany-webkit-debug finds another client already attached, its handshake goes unanswered. The device
then shows *"no handshake reply: another inspector client (e.g. Epiphany) is probably
attached"*, and epiphany-webkit-debug keeps retrying with backoff.

## Web UI

* **Devices**: state of each device (`attached`, `connected · no targets`, `waiting`,
  `paused`, …), the last error, and the current memory/CPU/latency of each attached page.
  Click a page to open its live session.
* **Sessions**: every session, newest first, with duration, end reason and peak memory.
  Click the session title to **rename** it. Session-wide notes sit above the charts.
  **Add note** (or **Alt**+click a chart) drops a timestamp comment at that time —
  zoom in first for a precise point, then click as many times as you need (Esc
  ends place mode). Hover the line to read it; click it to edit the text or the
  exact time. **Move on chart…** and another click relocates it. Notes are not
  drag-movable, so they cannot shift by accident. There is no cap on how many
  timestamp comments a session can hold.
  **Stop session** ends the live recording and keeps the inspector attached (so a
  later **Restart session** opens a new file without reconnecting). **Restart session**
  closes a live recording if needed and starts a new session on that device; if the
  device is paused it resumes recording. Pause on the device card still releases the
  inspector for Epiphany.
  **Reload** (top bar) pauses every inspector, re-execs the daemon, then recording
  resumes. Use it after replacing the binary; it does not run `install.sh`.
  Possible end reasons are `disconnect`, `target-closed` (web process exited or crashed),
  `stall`, `paused`, `stopped`, `restarted`, `reload`, `shutdown`, `removed`, `reconfigured`, and `unclean` (epiphany-webkit-debug itself was
  killed).
* **Charts**: memory (stacked by category), CPU (total and busiest threads), main-thread
  latency, WebSocket rates, and JS busy time. Cursors and zoom are synchronized across all
  charts. Vertical markers show full GCs, memory pressure, console errors, stalls,
  navigations, heap snapshots and WebSocket open/close.
  * Drag to zoom, **Ctrl** + wheel to zoom around the cursor, **Shift** + wheel to pan (a plain
    wheel scrolls the page), double-click to show the whole session.
  * ◀ ▶ pan; 5m/15m/1h show a fixed window ending at the newest data (empty on the left if the
    session is shorter); All fits the whole session and compresses as data arrives.
  * *Follow live* keeps the newest data in view. If the session ends and a new one starts on
    the same device (crash, reconnect), the view switches to the new one automatically.
  * New records are pushed to the browser the moment they are written. Older data is
    **backfilled** in the background: fetched newest first in small chunks, one at a time and
    limited to about 256 KB/s, so the live stream is never stuck behind a large transfer.
    Ranges still loading are **shaded amber and hatched** ("loading history"), and a badge
    next to *Follow live* shows the progress. Opening a session the daemon has not loaded yet
    no longer blocks it: the file is parsed in a background thread.
  * History is downsampled on the server to the view's resolution (average, plus min/max for
    total memory, CPU and latency). Zooming in fetches finer chunks for the new range while
    the coarse data stays visible underneath, so past sessions zoom just as well as live ones.
* **Events in view**: a table of the events in the visible range, filterable by kind. Click a
  row to zoom to ±30 s around it.
* **GC** and **Heap snapshot** buttons. Snapshots are saved in `<data-dir>/snapshots/`; you can
  load the JSON into the Web Inspector's Memory tab.

## Data format

```
<data-dir>/
  sessions/<device>/<device>_<UTCstart>_<conn>-<target>.ndjson   one file per session
  sessions/<device>/<id>.notes.json   rename, session notes, timestamp comments (optional)
  index.json        session index (derived; rebuilt from the files at startup)
  devices.json      devices added at runtime
  snapshots/        heap snapshots
```

Each line is one JSON object, with `k` = kind and `t` = UNIX time (seconds, ms precision) at
which epiphany-webkit-debug received the data:

```json
{"k":"session","t":…,"v":1,"id":"dev1_20261207T153547Z_1-1","device":"dev1","addr":"192.168.1.50:9222","name":"…","url":"…","caps":[…]}
{"k":"mem","t":…,"js":8200358,"jit":0,"images":12010000,"layers":4000000,"page":0,"other":48002000,"total":72212358}
{"k":"cpu","t":…,"usage":30.09,"threads":[{"n":"Main Thread","u":18.81,"type":"main"},…]}
{"k":"lat","t":…,"ms":0.56}
{"k":"gc","t":…,"type":"full","dur_ms":4.2}
{"k":"wsr","t":…,"rx_n":23,"rx_b":25340,"tx_n":4,"tx_b":16}          per-second WebSocket aggregate
{"k":"ws","t":…,"dir":"rx","req":"…","op":1,"len":812,"data":"…"}    with --ws-frames / --record-payloads
{"k":"ws_open"|"ws_close"|"ws_err"|"ws_hs",…}   {"k":"net","ph":"start|resp|done|fail",…}
{"k":"console","t":…,"level":"error","text":"…","url":"…","line":42}
{"k":"pressure"|"stall"|"stall_end"|"nav"|"note"|"heap"|"info",…}
{"k":"end","t":…,"reason":"disconnect","peak_mem":76767412}
```

Files are append-only and flushed every 250 ms (fsync every 10 s), so a crash loses at most a
few seconds. A file without an `end` line is listed as `unclean`.

Sizes are in bytes. CPU `usage` is a percentage of one core, so it can exceed 100 on
multi-core devices. On Linux, WebKit's memory categories add up to roughly the web process's
private resident memory; `jit` and `page` are always 0 there.

## REST / WebSocket API

| | |
|---|---|
| `POST /api/reload` | pause inspectors, re-exec the daemon, resume recording |
| `GET /api/status` | all devices with state, capabilities, targets and current values |
| `GET /api/devices` · `POST /api/devices` `{name?,host,port?,target_match?,auto_record?,auto_resume?}` | list / add a runtime device |
| `PATCH /api/devices/NAME` `{host?,port?,target_match?,enabled?,auto_record?,auto_resume?}` · `DELETE /api/devices/NAME` | edit / remove a runtime device |
| `POST /api/devices/NAME/pause` · `…/resume` | release / re-acquire the inspector |
| `POST /api/devices/NAME/command` `{cmd:"gc"\|"heap-snapshot", session?}` | run a command on the device |
| `GET /api/sessions?device=` | session index (includes `title`, `comment`, `markers`) |
| `GET /api/sessions/ID` · `PATCH /api/sessions/ID` `{title?,comment?}` | one session / rename and session notes |
| `POST /api/sessions/ID/stop` · `…/restart` | end the live recording (inspector stays up) / start a new session file |
| `POST /api/sessions/ID/comments` `{at,text}` | add a timestamp comment (`at` is UNIX seconds) |
| `PATCH /api/sessions/ID/comments/CID` `{at?,text?}` · `DELETE …/CID` | edit or remove a timestamp comment |
| `GET /api/sessions/ID/series?from=&to=&last=&points=` | downsampled series and events for a range |
| `GET /api/sessions/ID/raw` | the NDJSON file |
| `WS /ws` | server pushes `status`, `session` (start/end/update) and `tick` (session has new data) to every client. `session` `update` is sent when notes change. Client sends `{cmd:"subscribe",session}` → `{type:"subscribed",live,start,last}`, after which every record of that session arrives as `{type:"rec",rec}` as it is written; `{cmd:"history",session,from,to,points,threads?,req}` → `{type:"history",req,data}` (same shape as `/series`) for anything up to `last`. Also `{cmd:"pause"\|"resume"\|"gc"\|"heap-snapshot",device,session?,minutes?}`, `{cmd:"stop-session"\|"restart-session",session,device?}`, `{cmd:"pause-all"\|"resume-all"\|"reload"}` |

## How it works

WebKitGTK/WPE (since 2.28) run the remote inspector server (`WEBKIT_INSPECTOR_SERVER=ip:port`)
as a small binary protocol over TCP (`WTF::SocketConnection`). Each message is:

```
uint32 bodySize (big-endian) | uint8 flags (bit0 = little-endian GVariant) | name\0 | GVariant params
```

1. Client → `SetupInspectorClient (ay)` with a backend-commands hash. epiphany-webkit-debug sends a
   deliberately wrong hash, so that the server replies `DidSetupInspectorClient (ay)` with its
   full `InspectorBackendCommands.js`. That file lists the protocol domains the device was built
   with, and epiphany-webkit-debug uses it to detect, for example, whether `Memory`/`CPUProfiler` exist (they
   need `ENABLE_RESOURCE_USAGE`).
2. Server → `SetTargetList (ta(tsssb))` for each web process: (targetID, type, name, url,
   hasLocalDebugger). An empty list means that process went away. epiphany-webkit-debug attaches to every
   `WebPage` target with `Setup (tt)`.
3. Messages are exchanged with `SendMessageToBackend` / `SendMessageToFrontend (tts)`, each
   carrying an inspector-protocol JSON string. For WebPage targets, the page's agents live
   behind the **Target** domain. epiphany-webkit-debug waits for `Target.targetCreated` (type `page`), wraps
   its commands in `Target.sendMessageToTarget` and unwraps
   `Target.dispatchMessageFromTarget`. `Target.didCommitProvisionalTarget` (a navigation into
   a new web process) re-enables tracking on the new page target.
4. It enables `Memory.enable` + `Memory.startTracking`, `CPUProfiler.startTracking`,
   `Heap.enable`, `Console.enable`, `Network.enable` and (optionally)
   `ScriptProfiler.startTracking`, then records the resulting events.

Reconnection works like this. A socket error or EOF, a protocol error, or 3× `stall-timeout`
with no data at all from an attached page ends its sessions and schedules a reconnect with
exponential backoff. TCP keepalive (10 s idle, 3 × 5 s probes) and `TCP_USER_TIMEOUT` detect a
device that disappeared from the network.

### Caveats

* Timestamps are when epiphany-webkit-debug **received** the data. WebKit's own event timestamps are relative
  to the inspected page's stopwatch, so they aren't used.
* With the Network domain enabled, WebKit keeps copies of resource bodies for the inspector,
  which uses some memory on the device. Use `--no-network` to measure without it (WebSocket
  data then isn't available).
* A heap snapshot pauses the page and can need a lot of memory on the device.
* WebKit has no per-allocation tracking. "Allocations" are visible as JS heap growth between
  GCs, GC frequency and duration, and heap-snapshot class summaries.

## Testing without a device

`build/mock_device` speaks the same protocol and produces synthetic data:

```sh
./build/mock_device --port 9222 --crash-every 60 --nav-after 20 &
./build/epiphany-webkit-debug -d mock=127.0.0.1:9222 -D /tmp/epiphany-webkit-debug-data
# kill -USR1 <mock pid>  simulates a web-process crash; --hang-after/--drop-after/--no-memory test other paths
```

To test against a real WebKit, run any WebKitGTK/WPE browser with
`WEBKIT_INSPECTOR_SERVER=127.0.0.1:9222` and developer extras enabled (e.g. WebKit's
`MiniBrowser --enable-developer-extras=true URL`), then point epiphany-webkit-debug at `127.0.0.1:9222`.
