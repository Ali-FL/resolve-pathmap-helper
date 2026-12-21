# Resolve PathMap Helper

A standalone Windows tool that lets you put **any** path into DaVinci Resolve's
Path Mapping, even one you can't browse to: an old `A:\` path, a Mac
`/Volumes/...` path, or a dead network share.

It is the optional add-on backend for FL EDIT's live cloud path remap. FL EDIT
contains none of this; it only runs the exe (see `INTEGRATION.md`).

## Why it exists

Resolve's Path Mapping (Project Settings › Path Mapping / "Project Media
Locations") is the right way to relink moved media: it is stored **in the
project**, so it travels to every machine, cloud projects included. But to add
a Location, Resolve only offers an **Explorer folder picker**. You cannot type a
path. So if the old path no longer exists on any machine, you can't create the
mapping.

This tool removes that one limit. It does not touch the project database and does
not modify Resolve on disk. It only intercepts the folder picker's answer: you
pick any folder, and Resolve receives the path you chose instead. Resolve then
saves the mapping itself, through its own normal route.

## How it works

Resolve's picker is Qt's native Windows "common item dialog". Qt opens it with
`ole32!CoCreateInstance(CLSID_FileOpenDialog)`, a function `qwindows.dll` imports
normally. The core library patches that one import slot inside Resolve and
nothing else. After you click OK, it swaps the dialog's single result
(`IShellItem::GetDisplayName`) for your path. The interfaces involved are
unchanged since Windows 7, so Resolve updates do not affect it.

The job is **one-shot**: after one dialog the helper restores every patch it made
and unloads itself, so Resolve is left exactly as it was and nothing stays
running.

## Build

Needs Visual Studio 2022 Build Tools (C++). Run:

    build.bat

Output goes to `bin\`: `fl_pathmap.exe` and `fl_pathmap_core.dll` (keep them
together).

## Use

1. Open your project in DaVinci Resolve and go to the page with
   Project Settings › Path Mapping.
2. Start a one path map with the path you want stored:

       bin\fl_pathmap.exe run "A:\Rohmaterial"
       bin\fl_pathmap.exe run "/Volumes/Projekte/Dreh1"

   It loads the helper into the running Resolve, arms that path, and waits.
3. In Resolve, click **Add** under Project Media Locations and pick **any**
   folder that exists. Confirm.
4. The Location is stored as the path you armed. Set your own **Local Path** with
   Browse (that folder you can reach), and **Save**. The exe prints the stored
   path and exits.
5. To stop a pending run without using it: `bin\fl_pathmap.exe cancel`.

The tool is one-shot: `run` loads the helper, waits for one folder pick (hard
3-minute cap), then exits, and the helper restores its patches and unloads from
Resolve. Nothing stays running. Re-run for each path you need.

## Notes and limits

- Resolve must be **running** with the project open. No Resolve restart needed.
- Windows may flag loading a library into another process. If Defender blocks the
  exe, allow this one file.
- Only the Path Mapping use is intended. Because the job is one-shot and you
  trigger it right before clicking Add, other dialogs are not affected in
  practice; don't start a run and then open an unrelated file dialog first.
- It swaps the path string only. Whether that mapping then relinks your clips is
  Resolve's own job, exactly as if you had browsed to the path normally.

## Files

    src\core.cpp     the core library loaded into Resolve (does the swap)
    src\app.cpp      the one-shot helper exe (the front end runs this)
    build.bat        MSVC build
    bin\             built binaries (tracked, so users can install without MSVC)
    INTEGRATION.md   how FL EDIT drives this backend
