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
   arms the path with the NON-blocking command, which returns at once:

       fl_pathmap.exe arm "<old path>" --json
       -> {"ok":true,"armed":true,"path":"<old path>","attached":1,"already":0}

   Errors (exit non-zero), handle each before showing the guide:
   - `{"ok":false,"error":"resolve not running"}`  exit 3
   - `{"ok":false,"error":"core dll not found"}`   exit 2  (add-on not installed)
   - `{"ok":false,"error":"attach failed"}`        exit 5
3. FL EDIT shows a short guide (no countdown, minimal copy): do the Add + pick any
   folder in Resolve, set your own Local Path, Save — then click a **Done** button
   in FL EDIT. The exe has already exited; the helper sits dormant in Resolve.
4. The user drives it with Done, not auto-detection:
   - User clicks **Done** -> FL EDIT runs `fl_pathmap.exe cancel --json` (unloads
     the helper), returns to the Media module start page, and re-scans media. The
     re-scan is the confirmation (clips come online if the map took).
   - If the user does NOT click Done within 3 minutes -> FL EDIT silently runs
     `cancel` and returns to the Media start page. No countdown is shown.
One `arm` maps one path. For several old prefixes, repeat the flow per path.

(`run "<path>"` is a blocking CLI convenience that waits for the swap itself and
is NOT used by the UI; FL EDIT uses `arm` + `cancel`.)

## Lifecycle safeguards the front end MUST enforce

The helper must never sit loaded in Resolve while the user is not actively in the
cloud remap UI. With the `arm` command the exe already exits immediately; what
remains is the dormant helper inside Resolve, which FL EDIT ends by calling
`fl_pathmap.exe cancel --json` (so the helper unloads at once). Call `cancel`
when:

1. The user clicks Done, or the 3-minute silent timeout fires.
2. The user backs out of the path-map view.
3. The user switches to a different module (or the media module leaves the cloud
   remap view for any reason).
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
