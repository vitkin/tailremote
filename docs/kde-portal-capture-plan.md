# KDE Plasma capture backend plan

Status: Phase 0+1+2+3 implemented and verified on Kubuntu 26.04 (2026-12-14); display switching via per-display portal restore tokens verified (tag `v2.0.0+kde6`); portal input region targeting fix verified live (tag `v2.0.0+kde7`); upstream `main` (v2.1.0+) merged (tag `v2.1.0+kde1`, merge `f22f3f7`) with wrong-output token self-heal (`v2.1.0+kde2`), input-follows-actual-display (`v2.1.0+kde3`) and dialog re-prompt (`v2.1.0+kde4`) — all live-verified 2026-12-15; virtual displays via a long-lived portal keeper session + DPMS wake (`v2.1.0+kde5`) live-verified 2026-12-15; soft-keyboard text input (`v2.1.0+kde6`) live-verified 2026-12-15; receiver-keymap-driven text (`v2.1.0+kde7`) live-verified 2026-12-15. All KDE features ported onto upstream v2.2.0 as linear commits on top of `ad11d54` (tags `v2.2.0+kde1` onward, 2026-12-18): portal capture/input backends on the v2.2.0 backend vtables, receiver-keymap text input, actual-display stats/viewer label, input-follows-actual-display, selectable encoder + DMA-BUF policy. The fork then rebased onto upstream v2.3.1 (tag `v2.3.1+kde1`) adding the stream-diagnostics layer, and onto upstream v2.4.0 (tag `v2.4.0+kde1`, 2026-12-22) where the portal stack was restructured into a pure ScreenCast capture session plus a dedicated RemoteDesktop input session (see below) — fixing upstream's hybrid session, which had its ScreenCast options ignored by KWin and granted every monitor.
Target: Kubuntu 26.04, KDE Plasma 6.6 Wayland, xdg-desktop-portal 1.21, PipeWire 1.6.

## Verified on the target system

- `org.freedesktop.portal.ScreenCast` version 5, `AvailableSourceTypes = 7` (MONITOR | WINDOW | VIRTUAL), `AvailableCursorModes = 7` (HIDDEN | EMBEDDED | METADATA).
- PipeWire client library and daemon present (`libpipewire-0.3` 1.6.2).
- Wayland globals on KWin 6.6: `wl_output` v4, `zxdg_output_manager_v1` v3 (names, logical positions), `zwp_idle_inhibit_manager_v1`, `zwlr_layer_shell_v1`, `ext_data_control_manager_v1`.
- **Missing** on KWin: `zwlr_screencopy_manager_v1`, `zwlr_virtual_pointer_manager_v1`, `zwp_virtual_keyboard_manager_v1`. Current capture/input protocols do not exist on KDE.
- `org.freedesktop.portal.RemoteDesktop` v2 with `ConnectToEIS` and `AvailableDeviceTypes = 7` (keyboard/pointer/touch); libei 1.5 installed.
- `org.freedesktop.portal.Inhibit` v3 and `org.freedesktop.ScreenSaver.Inhibit/UnInhibit` available.
- `wl-clipboard` 2.2.1 works on this KDE session (`wl-paste --list-types` succeeds), so clipboard is not a capture blocker.

Consequence: capture must be rewritten as a ScreenCast-portal + PipeWire backend; input needs a separate RemoteDesktop/libei backend.

## Implementation status (verified 2026-12-14)

- Phase 0 (backend split) and Phase 1 (portal + MemFd SHM streaming) are
  implemented in the `vitkin/tailremote` fork, branch `main`, tagged
  `v2.0.0+kde2` (stream-output identification added after the browser E2E).
- Pacstall package `tailremote 2.0.0+kde2-pacstall1` builds and installs
  from that tag (`libsystemd-dev` build dep, `libsystemd0` runtime dep);
  `dpkg -V` clean, user unit at `/usr/lib/systemd/user/tailremote-host.service`.
- **Browser E2E verified (2026-12-14)**: `tailremote up --direct --allow-local`
  on localhost, viewer connected with no portal prompt (restore token),
  live desktop streamed smoothly, no errors. Known deviations found:
  - Viewer-requested display is a hint only — the restore token's monitor
    (DP-5) streamed even when eDP-1 was selected, while the viewer UI
    still labelled the session eDP-1. Fixed diagnostically in kde2: the
    backend now matches stream position/size to the enumerated output
    and logs `[portal] WARNING: stream is DP-5 ... but display eDP-1 was
    requested`. The viewer label itself still shows the requested id
    (cosmetic; fixing needs host/API plumbing for the actual output).
  - No desktop "show cursor" option in the viewer: upstream sends
    `showCursor:false` for desktop sessions (host cursor only in touch
    mode); the toggle works at the capture/API level (harness-verified).
- `tailremote status` reports `backend=portal, screencast-portal=ok`;
  `/api/status` lists eDP-1 / DP-3 / DP-5 with correct resolutions.
- Live capture verified: first connection shows the KDE share dialog and
  streams (~30 fps, 1920x1080); restore token
  (`~/.local/state/tailremote/portal-restore-token`, 0600) resumes later
  sessions silently (first frame ~0.1s, no dialog); cursor toggle
  restarts the session on the capture thread without re-prompting;
  settle replays emit; stop/disconnect releases the portal session.
- Deviation from the sketch below: `tr_capture_start` does **not** block on
  consent — the handshake runs on the capture thread so host locks/API
  never freeze while the user picks a screen; failures surface via logs
  and the absence of frames rather than a synchronous start error.
- `ctest` passes (2/2); build is `-Wall -Wextra -Werror` clean.
- **Phase 3 input verified (2026-12-14, tag `v2.0.0+kde3`)**: RemoteDesktop
  portal + libei backend (`tr_input_portal.c`, dispatcher split mirroring
  capture). Handshake runs on a dedicated thread; `ConnectToEIS` fd feeds
  an libei sender loop; absolute pointer maps through the EIS region
  narrowed to the target `wl_output`; restore token
  (`portal-input-restore-token`, 0600) reconnects silently. KDE impl quirk:
  `SelectDevices` must carry both `devices` (spec) and `types` (key the KDE
  impl reads) or it fails with "no devices to remotely control". Pacstall
  `2.0.0+kde3-pacstall1` adds `libei-dev`/`libei1`; `tailremote status`
  reports `Input: backend=portal, remotedesktop-portal=ok`.
- **Actual-display reporting verified (2026-12-14, tag `v2.0.0+kde4`)**:
  capture backends expose `actual_display_id` (portal: stream identified by
  position/size match; thread-safe under `frame_mu`). `/stats` adds
  `requestedDisplay`/`actualDisplay`; `/api/status` sessions add
  `displayId`/`actualDisplay`. Viewer corrects its toolbar label/title from
  the overlay's 5s `/stats` poll. Verified live: session requesting eDP-1
  streams DP-5 (restore token) and both endpoints report
  `actualDisplay=DP-5`. Pacstall lifecycle also verified: `-R` remove then
  `-I` reinstall of `2.0.0+kde4-pacstall1` clean (`dpkg -V` clean).
- **Selectable encoder + portal DMA-BUF verified (2026-12-14, tag
  `v2.0.0+kde5`)**: `$TAILREMOTE_ENCODER=nvenc|vaapi` override in
  `tr_encoder_create`/`tr_encoder_probe` (mirrors `TAILREMOTE_CAPTURE`/
  `TAILREMOTE_INPUT`; invalid values warn once and are ignored;
  `tailremote status` prints an `Enc override:` line when set; falls back
  to the NVENC→VA-API cascade when the preferred backend is unprobeable).
  Portal capture negotiates DMA-BUF only when DMA-BUF is wanted *and* the
  preferred encoder is VA-API: `EnumFormat` offers LINEAR + Intel
  X/Y_TILED modifiers (single-plane; no CCS), `ParamBuffers` requests
  MemFd|DmaBuf with a deeper pool, process callback dup's the fd, holds the
  `pw_buffer` in its slot until encode finishes (settle cache included),
  stable `dmabuf_id` from a process-wide counter (VA-API cache key).
  Slot release collects buffers under `frame_mu` and queues them after
  unlock with the PipeWire loop lock (avoids inverting the
  loop→`frame_mu` order). `tr_capture_disable_dmabuf` is now functional in
  the portal backend: it permanently clears the want flag and restarts the
  stream MemFd-only on the capture thread; host also pre-disables DMA-BUF
  at both capture-create sites unless VA-API is preferred, and the
  existing encode-failure downgrade remains as a backstop. Verified:
  VA-API harness 230/230 DMA-BUF frames encoded, 0 errors; NVENC harness
  rejects 1 DMA-BUF frame → MemFd restart → 285 clean frames; MemFd-only
  with both encoders clean; browser E2E (`TAILREMOTE_ENCODER=vaapi`) shows
  `encoder=vaapi_h264, capture=dmabuf`, video playing 1920x1080; default
  NVENC session shows `encoder=nvenc_h264, capture=shm` (no DMA-BUF
  offered). Why gated: this hybrid host renders on the Intel iGPU (KWin
  allocates the dmabufs there), so NVENC on the discrete GPU cannot import
  them cross-device, while iGPU VA-API can.
- **Display switching fixed (2026-12-14, tag `v2.0.0+kde6`)**: portal
  restore tokens are opaque and silently restore whichever monitor they
  were minted for (SelectSources has no "pick output X" option), so the
  backend now caches tokens per display (`portal-restore-token.<id>`),
  plus a `.display` sidecar naming the legacy single-file token's monitor,
  written at stream identification. Requesting a display with no cached
  token withholds the token and prompts once in the KWin dialog; that
  display then reconnects silently. A cached token explicitly rejected by
  the portal is discarded and the bring-up retries tokenless; waits
  interrupted by stop (`-4`) never discard. Verified: uncached DP-5
  prompted once → `actual=DP-5`; viewer switches DP-5↔eDP-1
  (`POST /api/sessions/<id>/display`) silent both ways with
  `actualDisplay` tracking; cursor-toggle restarts reuse the current
  display's token.
- **Input targeting fixed (2026-12-15, tag `v2.0.0+kde7`)**: the portal
  input backend only read EIS region 0 of the absolute-pointer device,
  which on KWin is eDP-1's rectangle, so the target-output narrowing
  never triggered for other displays and mouse/keyboard always landed
  on eDP-1 regardless of the selected display. The mouse-move path now
  iterates all libei regions and picks the one containing the target
  output rect, mapping normalized coordinates directly onto that output
  (`tr_input_set_output` already reset the target on display switch).
  All device regions are logged at resume, plus a one-line mapping log
  (or a WARNING if no region contains the target). Verified live
  (2026-12-15): pointer and keyboard follow the selected display
  across viewer switches (DP-5 ↔ eDP-1).
- **Upstream merge (2026-12-15, tag `v2.1.0+kde1`, merge `f22f3f7`)**:
  merged `github.LewisOrton/main` (84 commits, through v2.1.0 + 3) into
  `kubuntu` instead of rebasing (replay would have orphaned the published
  v2.0.0+kde1..kde7 tags). Upstream restructured `linux/src/` into
  `capture/`, `host/`, `encoder/`, `panel/`, `tailhttp/`, `transfer/`,
  `wol/`; KDE adaptations re-applied minimally on the new layout: upstream
  capture publics renamed to `hypr_capture_*` (+ `hypr_capture_actual_display_id`,
  `tr_capture_backend_hypr` vtable), upstream input publics renamed to
  `hypr_input_*` (`tr_input_backend_hypr` vtable; upstream `struct tr_input`
  kept in the backend TU, dispatcher keeps its opaque wrapper), host hunks
  (`displayId`/`actualDisplay`, `requestedDisplay`/`actualDisplay`, non-VA-API
  DMA-BUF guard in `tr_host_create_capture()`) ported into
  `host/tr_host_status.c` / `tr_host_sessions.c` / `tr_host_media.c`.
  Build `-Werror` clean, `ctest` 7/7, `tailremote status` still reports
  `backend=portal` for capture+input, pacstall `2.1.0+kde1-pacstall1`
  installed (`dpkg -V` clean; pacstall build's `ctest` also 7/7).
  KDE live re-test (portal capture + input targeting on the merged tree)
  still pending.
- **Wrong-output restore token self-heal (2026-12-15, tag
  `v2.1.0+kde2`)**: first live test on the merged tree showed only eDP-1
  being shared regardless of the selected display. Diagnosis: portal code
  was byte-identical to kde7; the on-disk token cached for DP-3 (minted
  2026-12-14) silently streamed eDP-1 (`[portal] WARNING: stream is eDP-1
  ... but display DP-3 was requested`), and nothing ever invalidated it,
  so every DP-3/DP-5 request reused a bad token forever. Fix in
  `portal_begin_stream`: when a token-sent stream identifies as a
  different output than requested, discard the requested display's cached
  token and retry tokenless (one dialog pick, then correctly cached);
  dialog picks that still differ are accepted (no retry loop).
  Pacstall `2.1.0+kde2-pacstall1` installed, `dpkg -V` clean, service
  restarted. Live re-verification pending.
- **Input follows actually streamed display (2026-12-15, tag
  `v2.1.0+kde3`)**: live test on kde2 showed control on the wrong display
  — DP-3 requested, DP-5 streamed after the re-prompt, but input stayed
  targeted at requested DP-3 (`[portal-input] abs-pointer target=DP-3`)
  because the host only called `tr_input_set_output()` with the
  requested display at switch time. Fix in `host/tr_host_media.c`
  (`on_capture_frame`, under `media_mu`): whenever
  `tr_capture_actual_display_id()` changes, sync input via
  `tr_input_set_output(input, actual)` (tracked in new
  `s->input_display_id`). Covers first frame, switches, cursor-toggle
  restarts, and dialog-pick mismatches; hypr backend reports
  actual == requested so is unaffected. Pacstall
  `2.1.0+kde3-pacstall1` installed, `dpkg -V` clean, service restarted
  on kde3. Live re-verification pending.
- **Re-prompt on wrong dialog pick (2026-12-15, tag `v2.1.0+kde4`)**:
  live re-test on kde3: the viewer selection cannot be passed through
  ScreenCast `SelectSources`, so with no token for DP-3 each DP-3 request
  prompted in the KWin dialog; wrong picks (eDP-1 at 19:16:22/19:17:02/
  19:18:30, DP-5 at 19:16:22) were accepted, forcing viewer re-selection.
  Dialog appears only when the requested display has no cached token —
  perceived as "sometimes dialog, sometimes not". At 19:18:58 the correct
  DP-3 pick minted the DP-3 token; from 19:19 switching DP-3/DP-5/eDP-1
  was silent and correct, input following the streamed display (kde3).
  Fix in `portal_begin_stream`: loop on output mismatch — token-sent
  mismatches discard the token (kde2), dialog-pick mismatches re-prompt
  tokenless immediately, up to 3 dialog picks per bring-up, then accept;
  cancelling the dialog aborts. Pacstall `2.1.0+kde4-pacstall1`
  installed, `dpkg -V` clean, service restarted.
  **Live-verified 2026-12-15**: with all `portal-restore-token.*` files
  removed, first selection of each display showed the thumbnail dialog
  and minted that display's token (eDP-1 19:40:28, DP-5 19:40:43, DP-3
  19:40:57 — each `stream is <requested>`); re-selecting a display then
  connected silently via its cached token (`using restore token cached
  for …`), no dialog. This is the intended behavior.
- Virtual displays + DPMS wake (`v2.1.0+kde5`, commit `c13a556`):
  KWin's portal `VIRTUAL` source creates a real `wl_output`
  (`Virtual-virtual-xdp-kde-`, 1920x1080 fixed) for the lifetime of its
  ScreenCast session. The portal backend keeps one long-lived "keeper"
  VIRTUAL session owning that output; `tr_capture_ensure_headless` starts
  it (polling enumeration for the new `Virtual-*` output, now reported
  with `headless=true` so status shows `isVirtual`), captures on the
  virtual display fan out from the keeper's PipeWire node via their own
  `OpenPipeWireRemote` calls, and `tr_capture_remove_headless` closes the
  keeper (the output disappears). Limitations: KWin fixes the size at
  1920x1080 (requested geometry is advisory; a mode POST while the keeper
  runs is a no-op), and the keeper cursor is always embedded. DPMS wake:
  capture start calls `org.freedesktop.ScreenSaver.SimulateUserActivity`
  (KWin owns that service) so idle-powered-off outputs come back before
  the first frames. Pacstall `2.1.0+kde5-pacstall1` installed,
  `dpkg -V` clean, service restarted.
  **Live-verified 2026-12-15**: capture-API harness against the built
  objects — ensure created the output (`headless=1` @5760,60), two
  sequential captures streamed frames from the keeper node (DMA-BUF
  negotiated), remove deleted the output; installed service — `POST
  /api/displays` created it (`isVirtual:true`, visible to
  `kscreen-doctor`), `DELETE /api/displays/<id>` removed it, no wake
  errors in the journal. A full viewer session on the virtual display
  (stream + EIS input) still deserves a manual check; input targeting
  reuses the kde3 actual-display sync because the keeper output is a
  real `wl_output` rect.
- Soft-keyboard text input (`v2.1.0+kde6`, commit `c228e03`): Chrome on
  Android + Gboard composes text client-side and sends `{type:"text"}`
  chunks (web/input-touch.js) — the host used to drop them because the
  input API had no text concept. Added `tr_input_text()` with a backend
  `text` slot in both backends: UTF-8 is decoded (`tr_input_textmap.h`)
  and each codepoint tapped as evdev key(s) on the US layout, holding
  Shift temporarily for shifted symbols (portal: real ShiftLeft key
  events around the tap unless already held; hypr: depressed-modifier
  override). Non-US-layout characters are skipped with a journal note.
  **Live-verified 2026-12-15**: harness typed through the portal EIS
  path into Kate — `Hello, Gboard! Zig-Zag? 42 (ok) [yes] #tag $5 100%
  a/b "q" ~x` landed byte-exact (all shifted symbols correct).
- Receiver-keymap text input (`v2.1.0+kde7`, commit `f9d3e6b`): KWin
  attaches its session XKB keymap to the EIS keyboard device
  (`ei_device_keyboard_get_keymap()`, probed 2026-12-15: type XKB, 42,333
  bytes). The portal backend now indexes that keymap into typable taps —
  (evdev keycode, Shift/Mod3/Mod5 mask) per UTF-8 text via
  `xkb_keymap_key_get_mods_for_level`, modifier keys located by simulating
  presses, and dead-key compositions found by simulating dead+base taps in
  a fresh `xkb_state` — and replays them, so text follows the host session
  layout. When no receiver keymap is available it falls back to the kde6
  US table; characters absent from the layout at every level are skipped
  with a journal note. Needs `libxkbcommon-dev` at build (pacscript
  makedepends; runtime `libxkbcommon0`). Hyprland backend unchanged (its
  uploaded keymap is our own US map, exact by construction).
  **Live-verified 2026-12-15**: portal harness typed into Kate including
  `é` (direct level entry in the host keymap) — byte-exact; journal:
  `loaded receiver keymap for text input: 142 taps (0 dead-key
  compositions)`.
- **Ported onto upstream v2.2.0 (2026-12-18, `v2.2.0+kde1`+)**: instead of
  another merge, KDE functionality was re-applied feature-by-feature onto
  upstream v2.2.0 (`64307ed` + `ad11d54`) as linear commits on top of the
  fork's `main` (no rebase; prior `v2.0.0+kde*`/`v2.1.0+kde*` tags stay
  ancestors). Capture backend split lives in
  `linux/src/capture/tr_capture.c` + `tr_capture_backend.h` with
  `tr_capture_hypr.c` (renamed public entrypoints to `hypr_capture_*`) and
  `tr_capture_portal.c` (cursor callback dropped to match upstream API);
  input split lives in `linux/src/tr_input.c` + `tr_input_backend.h` with
  `tr_input_wayland.c` renamed to `hypr_input_*` and
  `linux/src/tr_input_portal.c` (receiver-keymap text via xkbcommon).
  Host adaptations: text datachannel handler and actual-display input sync
  in `host/tr_host_media.c`, `displayId`/`actualDisplay` in
  `host/tr_host_status.c`, `requestedDisplay`/`actualDisplay` in
  `host/tr_host_sessions.c`, DMA-BUF guard in `tr_host_create_capture()`.
  Encoder preference lives in `encoder/tr_encoder.c`; viewer label fix in
  `web/app.js` + `web/overlay.js`; diagnostics in `main.c`. Build clean
  with `-Wall -Wextra -Werror`, `ctest` 10/10, live host on KDE: portal
  capture/input initialized, EIS devices + receiver keymap (142 taps)
  loaded, `/stats` reports `requestedDisplay`/`actualDisplay = eDP-1`, and
  soft-keyboard text (`héllo123`) landed byte-exact in kdialog.

## Architecture

Keep `linux/include/tr_capture.h` as the contract so host, panel and `main.c` stay unchanged where possible.

```
src/capture/tr_capture.c          dispatcher: pick backend, forward all tr_capture_* calls
src/capture/tr_capture_hypr.c     Hyprland implementation behind the dispatcher
src/capture/tr_capture_portal.c   KDE backend (portal DBus + PipeWire stream)
src/tr_input.c                    input dispatcher
src/tr_input_wayland.c            Hyprland input backend (hypr_input_*)
src/tr_input_portal.c             KDE input backend (RemoteDesktop + libei)
```

(v2.0.0–v2.1.0 layout was flat under `src/`; the v2.2.0 port above uses the
capture/input subdirectories introduced upstream.)

Backend selection (runtime, not compile-time), first match wins:

1. `TAILREMOTE_CAPTURE=hypr|portal` explicit override.
2. `HYPRLAND_INSTANCE_SIGNATURE` set (or `hyprctl` reachable) -> `hypr`.
3. `XDG_CURRENT_DESKTOP` contains `KDE` or `org.freedesktop.portal.ScreenCast` is owned and PipeWire is built in -> `portal`.
4. Otherwise `hypr` (legacy default).

Portal backend is compiled only when both PipeWire and a DBus client library are found; otherwise the dispatcher falls back to `hypr` with a clear diagnostic.

CMake:
- `pkg_check_modules(LIBSYSTEMD QUIET IMPORTED_TARGET libsystemd)` (preferred, `sd-bus`; already a runtime dependency via systemd user service) or `libdbus-1` if sd-bus is undesirable.
- Compile `tr_capture_portal.c` and define `TAILREMOTE_HAS_PORTAL=1` only when `PIPEWIRE_FOUND AND LIBSYSTEMD_FOUND`.
- Keep wayland-client link (needed for display enumeration and existing code).
- Add portal source to `TR_LINUX_SOURCES` conditionally.

## Component design (`tr_capture_portal.c`)

### 1. Display enumeration

`tr_capture_list_displays()` must stop calling `hyprctl` on KDE. Use a short-lived Wayland connection (`wl_display_connect`) + `wl_registry`:
- `wl_output` v4 for mode (`width x height @ refresh`), scale, geometry.
- `zxdg_output_manager_v1` for output name (`DP-1`, `eDP-1`, ...) and logical position (`logical_x/y`).
- Fill `tr_display_t`: `id` = `name`, `name` = description/model, `x/y` = logical position, `width/height` = physical mode, `refresh_hz`, `scale`, `headless=false`, `primary` = best effort (first output at 0,0 or first output; KScreen primary is not exposed by xdg-output; optional `kscreen-doctor` subprocess if accurate primary is required).
- Resolve the compositor socket when running as a systemd user service: use `WAYLAND_DISPLAY`, else first `/run/user/<uid>/wayland-*`; ensure `XDG_RUNTIME_DIR` is set. Same for `DBUS_SESSION_BUS_ADDRESS` (else `unix:path=/run/user/<uid>/bus`).
- `tr_capture_ensure_headless()` / `tr_capture_remove_headless()` (implemented in kde5): one long-lived keeper `VIRTUAL` ScreenCast session owns the virtual output; captures on it fan out from the keeper's PipeWire node (`OpenPipeWireRemote` per capture). KWin fixes the size at 1920x1080 and the keeper cursor is always embedded; removing the headless display closes the keeper session.

### 2. Portal session handshake (DBus)

Use async `Request` responses; always subscribe to `org.freedesktop.portal.Request.Response` before issuing the method call, and use unique `handle_token` values (`tailremote_<pid>_<seq>`) to build the expected request path (`/org/freedesktop/portal/desktop/request/<sender>/<token>`).

Per capture session:

1. `CreateSession({"handle_token", "session_handle_token"})` -> `session_handle`.
2. `SelectSources(session_handle, {types=MONITOR(1), multiple=false, cursor_mode=HIDDEN(1)|EMBEDDED(2), persist_mode=2, restore_token?})` -> `restore_token` saved to `${XDG_STATE_HOME:-~/.local/state}/tailremote/portal-restore-token` (0600).
3. `Start(session_handle, parent_window="", {"handle_token"})` -> `streams a(u)`: take node id and properties (`size`, `position`, `id`, `mapping_id`).
4. `OpenPipeWireRemote(session_handle)` -> PipeWire fd, passed to `pw_context_connect_fd()`.
5. `org.freedesktop.portal.Session.Close` on destroy; `twoway=false` for calls that return immediately.

Notes:
- `display_id` is only a hint: the portal picker lets the user choose the monitor/window. The stream's actual size drives encoder reconfiguration already handled in `on_capture_frame()`. Log actual stream props; do not fail because the user picked a different output.
- First capture shows the KDE portal dialog (from the host user service, on the host desktop). With `persist_mode=2` + stored restore token subsequent sessions should start silently. If a call with the token fails/cancels, retry once without the token to re-prompt.
- Handshake runs on the capture thread, **not** synchronously in `tr_capture_start()` (implemented deviation): callers may hold host locks, so blocking on the user's dialog answer would freeze the API. `Response` with `response != 0` (cancelled/denied) is logged as a start failure on that thread; the host stays healthy and the next capture retries.
- A cancelled/revoked portal session can arrive asynchronously later (`Request.Response` or stream state); stop the stream, log, and let the next capture recreate the session.

### 3. PipeWire stream

- Once per process: `pw_init()`; `pw_context_new()`/`pw_properties_new` per capture (or one shared thread loop with per-stream context; keep it simple: one `pw_thread_loop` per capture like the existing per-capture thread).
- `pw_stream_new()` with `media.type=Video`, `media.category=Capture`, `media.role=Screen`, `client.name=tailremote`.
- `pw_stream_connect()` with input direction and params:
  - `SPA_PARAM_EnumFormat`: `SPA_FORMAT_VIDEO_format` = `BGRx`, `BGRA`, `RGBx`, `RGBA` mapped to DRM `XRGB8888`, `ARGB8888`, `XBGR8888`, `ABGR8888` (all four already supported by both encoders); include modifiers if requesting DMA-BUF.
  - `SPA_PARAM_Buffers`: `dataType = MemFd | DmaBuf` (or `MemFd` only when `tr_capture_disable_dmabuf()` was called or memfd fallback is active).
- `param_changed` callbacks:
  - `SPA_PARAM_Format`: read `spa_video_info_raw` (size, stride, format, fps, modifier). Update frame geometry; resolve DRM format from SPA format.
  - `SPA_PARAM_Buffers`/caps: inspect supported data types & modifiers (`SPA_META_VideoCaps` if advertised) and call `pw_stream_update_params()` with the chosen `Buffers` param. On KDE/NVIDIA where `tr_encoder_encode()` rejects DMA-BUF, `tr_host` calls `tr_capture_disable_dmabuf()`; the portal backend sets the flag and renegotiates the stream to MemFd (pause/update params/resume or update params and wait for new format/buffers; keep an already-received SHM frame path as fallback).
- `process` callback (runs on PipeWire thread):
  - `pw_stream_dequeue_buffer()`, validate `datas[0].chunk` and buffer type.
  - DMA-BUF: `dup(datas[0].fd)` (keeps the dma-buf alive after queueing the pw_buffer back), record offset/stride/size, `is_dmabuf=true`, `drm_modifier`, `dmabuf_id` from a counter.
  - SHM (MemFd): copy pixels into a preallocated slot of matching stride/size, `is_dmabuf=false`.
  - `pts_us`: `pw_buffer->time` converted ns->us when non-zero, else `mono_us()`.
  - Push into a single-slot/ring queue consumed by an encode worker thread (same model as `tr_capture_hypr.c`), then `pw_stream_queue_buffer()` back to PipeWire. Never call `on_frame` from the PipeWire callback.
- Pacing: portal streams have no fps setting. Apply target-fps throttling in the capture layer (drop frames arriving faster than `1/target_fps`, never queue more than one pending frame) while letting changed-content frames through when static.
- `tr_capture_request_settle()`: synthesize the existing 6-step refinement by re-emitting the last queued frame at `k_settle_intervals_ms` intervals with `is_settle=true` (cache last SHM copy or dup'd dmabuf fd).
- Format details: SPA `BGRx` is memory order B,G,R,x => DRM `XRGB8888` on little-endian; `BGRA` => `ARGB8888`; `RGBx` => `XBGR8888`; `RGBA` => `ABGR8888`. Verify mapping with the VA-API/NVENC encoder path on real frames; no y-invert is expected from KWin streams.
- Idle inhibit: while streaming/active, inhibit screen blanking. Either `org.freedesktop.portal.Inhibit.Inhibit(session, "screen", ...)` or `org.freedesktop.ScreenSaver.Inhibit("tailremote", "Screen capture in progress")` / `UnInhibit` on stop (simple with the same sd-bus connection; do not create a dummy Wayland surface). The existing `tr_input_set_idle_inhibit` path via `zwp_idle_inhibit_manager_v1` is advertised by KWin, so keep that as-is.

### 4. Cursor

- Choose `cursor_mode` at `SelectSources`: `EMBEDDED` when `tr_capture_set_show_cursor(cap, true)` (called before start by host), `HIDDEN` for false. `METADATA` drawing is not needed initially.
- Runtime `showCursor` toggles (`tr_capture_set_show_cursor` after start): portal cannot change mode on a live session. Tear down and recreate the portal session/stream with the new cursor mode, reusing the stored restore token so it should not re-prompt; do it on the capture thread (set an atomic `cursor_dirty` flag + wake eventfd like the Hyprland backend).
- `on_cursor` callback is a no-op in host today, so metadata support can stay deferred.

### 5. Lifecycle and threading

Mirror `tr_capture_hypr.c` state machine:
- `tr_capture_create`: allocate config/atomics, no blocking work.
- `tr_capture_start`: create thread only (never blocks on consent); thread performs DBus handshake + PipeWire connect, then loops. Handshake/connect failures are logged on the capture thread; no frames flow until consent + stream are up.
- `stop`: signal stop, close portal session + disconnect `pw_stream`, join thread, free buffers.
- `destroy`: stop + free.
- Cleanup on all error paths (unref stream/context, close portal fd, close session, free token/strings), `-Wall -Wextra -Werror` clean.

## Host / API touch points

- No changes needed in `tr_host.c` for basic capture: it already handles arbitrary frame sizes, DMA-BUF fallback via `tr_capture_disable_dmabuf()`, settle requests, cursor toggle, and capture recreation on display switch.
- `main.c` diagnostics: add portal availability and active backend to `tailremote status`; detect KDE env and report portal info instead of Hyprland only.
- Display switching via `/api/session/.../display` recreates the capture, which on KDE means a portal picker prompt unless the restore token maps to the same selection. Document that KDE monitor selection is user-driven; consider hiding/relabelling the display list for the portal backend later.
- Capture failure message currently says "Wayland capture failed to start"; fine, maybe mention portal/consent in logs.
- `tr_panel_wayland.c` uses `tr_capture_list_displays` (works via new enumeration) and layer-shell (verified present on KWin).

## Adjacent KDE gaps (not part of capture backend, needed for parity)

1. **Input injection (main blocker for remote control):** `tr_input_wayland.c` binds `zwlr_virtual_pointer_manager_v1` and `zwp_virtual_keyboard_manager_v1`, neither advertised by KWin. Implement a RemoteDesktop-portal backend (`CreateSession` + `SelectDevices(KEYBOARD|POINTER)` + `Start` + `ConnectToEIS`) using libei, mapping the existing `tr_input_*` calls to EIS devices. Falls back to current protocol when globals exist (Hyprland).
2. **Virtual displays:** see section 1; reject cleanly in Phase 1, design host-level change before implementing.
3. **Idle detection / DPMS:** `tr_capture_hypr.c` uses `hyprctl dispatch dpms on`; portal backend has no wake equivalent. `org.freedesktop.ScreenSaver.SimulateUserActivity` or `org.kde.KWin` DPMS DBus can be added later if wake behavior is required.
4. **Clipboard/DnD:** `wl-clipboard` verified working on KWin 6.6 (`ext_data_control_manager_v1` present); DnD/drop-target still rely on `hyprctl` and are feature-degraded on KDE.

## Implementation order and acceptance checks

### Phase 0: backend split (no behavior change) — DONE
- Add dispatcher `tr_capture.c`, rename existing file to `tr_capture_hypr.c`, add CMake option/defines.
- Acceptance: builds clean on Kubuntu with Hyprland backend still compiled; Hyprland code path unchanged by inspection; `tailremote status` works. ✅ verified

### Phase 1: portal + SHM streaming (view-only) — DONE
- Wayland xdg-output display enumeration; DBus portal handshake with restore token; PipeWire stream requesting MemFd only; embedded/hidden cursor; encode worker; settle; idle inhibit; clean error messages.
- Acceptance on Kubuntu 26.04 KDE:
  - `tailremote status` lists real monitors with names/resolution/position/scale. ✅
  - First viewer connection triggers KDE "Share screen" dialog; after selection, viewer shows live desktop. ✅ browser E2E 2026-12-14 (smooth live video; token minted in earlier harness run, so no dialog appeared during E2E)
  - Second session reuses restore token (no dialog) while token valid; cancel dialog yields clear failure and host stays healthy. ✅ token reuse verified in E2E; cancel path implemented, not re-tested live
  - Static screen does not spin CPU; target fps respected; stop/disconnect releases portal session and PipeWire fd. ✅ frame pacing + clean stop verified in capture harness
  - `showCursor` true/false behaves correctly before start; runtime toggle restarts stream silently. ✅
  - `ctest` still passes; `-Wall -Wextra -Werror` clean. ✅

### Phase 2: DMA-BUF + fallback ✅
- Negotiate DMA-BUF formats/modifiers; verify zero-copy path with VA-API (Intel/AMD) and fallback to MemFd on NVIDIA/NVENC (which rejects dmabuf today).
- Acceptance: frame delivery works on both paths; toggling dmabuf off renegotiates without session restart; no leaked fds. ✅ verified kde5 (see Implementation status): VA-API zero-copy encode, NVENC MemFd-only (pre-disabled + encode-failure downgrade restart), cursor-toggle restart re-negotiates both modes, clean stops.

### Phase 3: KDE parity
- RemoteDesktop/libei input backend; virtual display investigation (host model change); ScreenSaver wake/DPMS; docs/README KDE caveats; package recipe build validation.
- Input backend ✅ implemented + live-verified (kde3): EIS connects, absolute/relative/keyboard devices resume, token reuse silent, real binary starts clean. Remaining: virtual-display host model, DPMS wake.

## Risks

- Portal dialog blocking offer negotiation: expected on first run; needs documentation and clear failure if cancelled. Restore token persistence must be configurable/removable.
- KWin virtual output semantics do not match host's pre-create + target-by-id virtual display model; Phase 1 must return an explicit unsupported error instead of silently failing.
- DMA-BUF negotiation/format modifier handling is the most error-prone part; ship MemFd-only first and add DMA-BUF behind the existing fallback.
- Running under `systemd --user` requires `WAYLAND_DISPLAY`/`DBUS_SESSION_BUS_ADDRESS`; add fallback resolution from `/run/user/<uid>`.
- `tr_capture_list_displays` is called on hot paths (status polling); opening a Wayland connection per call is costly -- cache with a short TTL or keep a dedicated enumeration connection.

## v2.4.0+kde1: session split on upstream's portal stack

Upstream v2.4.0 grew its own portal implementation (`linux/src/capture/tr_portal_*.c`,
`tr_capture_pipewire.c`, `linux/src/input/tr_input_portal.c`). Its physical captures
used one **hybrid** session: `CreateSession`/`SelectDevices`/`Start` on
`org.freedesktop.portal.RemoteDesktop` with `ScreenCast.SelectSources` bolted onto the
same handle. KWin ignored the ScreenCast options in that shape and granted **every**
output, so the capture stream spanned all monitors (5760x1297 on a 3-monitor desktop,
downscaled to 1920x432 by the capture fit) no matter which display the viewer asked
for or which monitor the dialog picked.

The fix (commit `388f2a8`) restores the fork's proven topology inside upstream's code:

- **Capture: a pure ScreenCast session** — `CreateSession`/`SelectSources`/`Start` all
  on `org.freedesktop.portal.ScreenCast`, with the fork's option shape (scalar monitor
  `types`, `multiple=0`, explicit `cursor_mode`, `persist_mode=2`, and the display's
  **per-display restore token** in `SelectSources`). KWin shows the monitor picker at
  `Start`; the granted stream is one monitor.
- **Input: a dedicated RemoteDesktop session** — `CreateSession`/`SelectDevices`
  (`devices` + `types`, `persist_mode=2`, its own input restore token in
  `portal_input_restore_token`)/`Start`, then `ConnectToEIS` for libei input. Input
  failure is non-fatal: capture continues and the `Notify*` fallback targets the input
  session. The monitor thread already polls the EIS fd. KWin's dedicated RD session
  exposes one EIS region per output with an **empty `mapping_id`**, so absolute
  pointer coordinates map onto the captured output's logical rect (from the monitor
  thread's `wl_output`/xdg-output match), falling back to the matching `mapping_id`
  region or region 0.
- **Virtual-display captures keep upstream's hybrid flow** unchanged.
- Per-display restore tokens (`portal_restore_token.<display>`) plus actual-output
  tracking: the monitor thread matches the stream to a `wl_output` and re-files a
  token saved under a requested display that the compositor granted to a different
  one, so the granted display reconnects silently and the requested one prompts again.

The fork's monolithic `tr_capture_portal.c` / `tr_input_portal.c` design documented
above is superseded for physical captures by this split; the portal protocol facts,
per-display token semantics and actual-display matching carry over.

## Ubuntu / Kubuntu `.deb` packaging

- Packages are built with upstream's `linux/packaging/deb/build-deb.sh` (prebuilt
  binary + version + arch -> `tailremote_<version>_<arch>.deb`); CI builds on Ubuntu
  24.04 runners (glibc 2.39 baseline), so one package per architecture serves Ubuntu /
  Kubuntu 24.04 and 26.04.
- `.github/workflows/ubuntu-packages.yml` builds both architectures (cmake + ctest +
  the deb), then publishes on `v*` tags (or a manual dispatch, draft by default) with
  fork asset names: `tailremote-<version>-<arch>.deb`, the `tailremote-<arch>.deb`
  latest aliases, `install-ubuntu.sh` and `SHA256SUMS.txt`, plus build-provenance
  attestations.
- `linux/packaging/ubuntu/install.sh` (fork-owned) downloads the matching alias for
  the running system's architecture, verifies SHA-256, installs with apt and enables
  + starts the per-user service as the normal desktop user.
