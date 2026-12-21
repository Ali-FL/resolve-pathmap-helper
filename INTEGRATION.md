# FL EDIT integration contract

How FL EDIT (the front end) talks to this backend. FL EDIT contains **none** of
the process-attach or dialog-swap logic; it only runs `fl_pathmap.exe` and reads
its output. Windows only. On macOS this backend does not exist and the cloud
live-remap must be grayed out.

## Where the exe lives

The backend is an optional add-on installed into FL EDIT's install directory,
suggested layout:

    <FL EDIT install>\addons\resolve-pathmap\bin\fl_pathmap.exe
                                              \fl_pathmap_core.dll   (next to the exe)

Keep the core library next to the exe. FL EDIT locates the exe there; if it is
absent, the backend is "not installed" and the cloud option offers to install it
(see the add-ons page).

## Handshake

Run once to check presence and compatibility:

    fl_pathmap.exe version --json   ->  {"ok":true,"version":"1.0.0","protocol":1}

`protocol` is the contract version. FL EDIT should accept `protocol == 1`. If it
differs, treat the add-on as needing an update.

## The cloud live-remap flow

1. User opens the cloud path-map menu, types a path OR picks a recommendation.
   The path is the OLD path the project expects (e.g. `A:\Rohmaterial`, or a Mac
   `/Volumes/...` path). Any string is allowed; do not validate it as a local
   path.
2. FL EDIT checks Resolve is up and the project is open (its own gateway), then
   spawns the one-shot worker:

       fl_pathmap.exe run "<old path>" --json       (default 180 s hard cap)

   This loads the helper into Resolve, arms the path, and BLOCKS until one folder
   dialog is swapped or it times out. It prints one JSON line and exits. The
   helper then unloads itself from Resolve. The exe is never left running. The
   timeout is a HARD 3-minute cap enforced by the exe itself; a larger --timeout
   is clamped.
3. While `run` is blocking, FL EDIT shows the guide: "In Resolve open Project
   Settings > Path Mapping (Project Media Locations), click Add, and pick ANY
   folder that exists. It will be stored as <old path>."
4. Read the exit / JSON:
   - `{"ok":true,"served":true,"path":"<old path>"}`  exit 0  -> stored. Tell the
     user to set their own Local Path with Browse and Save, then re-scan media.
   - `{"ok":true,"served":false,"timeout":true}`  exit 6  -> nothing changed.
   - `{"ok":false,"error":"resolve not running"}`  exit 3
   - `{"ok":false,"error":"attach failed"}`  exit 5
   - `{"ok":false,"error":"core dll not found"}`  exit 2
One `run` maps one path. For several old prefixes, repeat the flow per path.

## Lifecycle safeguards the front end MUST enforce

The exe must never be alive while the user is not actively in the cloud remap UI.
FL EDIT owns the spawned `run` process (keep its handle) and ends it on every
exit path by: terminating the process if still alive, AND calling
`fl_pathmap.exe cancel --json` (so the helper unloads at once). Do this when:

1. The user backs out of the path-map submenu.
2. The user switches to a different module (or the media module leaves the cloud
   remap view for any reason).
3. The `run` call returns served, timeout, or any error.
4. (Belt and suspenders) on FL EDIT startup, call `cancel` once to clear any
   stale state left by a previous crash; optionally call `status` first.

After the exe closes for ANY reason (served, timeout, cancel, back-out, module
switch), reset the media module's path-map UI back to the step where the user
chooses **Cloud** vs **Local**. The user must consciously re-open the cloud part
to spawn the exe again. The UI must never sit in the "armed / waiting for pick"
state without a live exe behind it.

The backend backstops this too: on the 3-minute hard timeout the exe exits and
the helper unloads; and if the exe is ended without `cancel`, the helper drops a
forgotten arm after 5 minutes and unloads on its own. But the front end should
not rely on those — close it explicitly.

### Suggested extra guards (optional)
- Before spawning, call `status --json`; if `active` is non-empty or `armed` is
  true from a previous session, call `cancel` first, then spawn.
- Treat loss of window focus or app-quit as a module switch: cancel the job.
- Show the armed path in the guide text so the user confirms what will be stored
  before they click Add.

## Status (optional, for a live panel)

    fl_pathmap.exe status --json
    {"ok":true,"version":"1.0.0","protocol":1,"resolve_running":true,
     "pids":[1234],"active":[1234],"armed":true,"armed_path":"A:\\Rohmaterial",
     "last_result":null}

`active` lists the Resolve pids currently carrying the helper. Note JSON escapes
backslashes: `A:\Rohmaterial` -> `"A:\\Rohmaterial"`.

## Guarantees / limits

- The exe is one-shot: it does a single job and exits. It is not a daemon.
- The helper lives inside Resolve only for the one job, then restores every patch
  it made (import slot + dialog vtable) and unloads. Resolve is left untouched.
- Resolve must be running with the target project open. No Resolve restart.
- It only swaps a folder-picker result. Whether the resulting mapping relinks
  clips is Resolve's own job, exactly as if the path had been browsed to.
- The path mapping is stored in the project (cloud projects included), so it
  reaches every machine. Each user still sets their own Local Path by Browse.

## What FL EDIT must NOT do

- Do not implement process-attach, library loading, or dialog interception in
  FL EDIT. That is entirely this backend's job.
- Do not edit `.config.data` or any project database for the cloud path (that is
  the separate, local-only DB editor, built inside FL EDIT later).
