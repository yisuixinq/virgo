virgo
=====
Virtual Desktop Manager for Windows

Features:
- lightweight single-file Win32 app (~29 KB on disk, freestanding `-nostdlib` build)
- 8 virtual desktops (change `NUM_DESKTOPS` and recompile for more)
- tray icon shows the current desktop number
- runs as a single instance: launching a new `virgo.exe` hands over to it
  (new process takes over desktop state, old process exits without restoring windows)
- crash/shutdown safe: state is saved to `virgo.state` + a `virgo_desk`
  window property, so hidden windows are taken over again after a crash/restart
- needs administrator rights (`requireAdministrator` manifest) so it can also
  hide/show elevated app windows (Excel, Everything, ...)

Hotkeys:

        ALT + 1..8             -> changes to desktop 1..8
        ALT + SHIFT + 1..8     -> moves active window to desktop 1..8
        ALT + CTRL + SHIFT + Q -> exits the program and shows all windows
        ALT + CTRL + SHIFT + S -> enables/stops handling of other hotkeys

Tray right-click menu:

        Switch to Desktop        -> switch to Desktop 1..8 (current one checked)
        Move <app> to            -> move the active window exclusively to Desktop 1..8
        Enable Hotkeys           -> same as ALT + CTRL + SHIFT + S
        Start with Windows       -> toggle auto start (HKCU Run key)
        Refresh Windows          -> re-scan and sync window ownership now
        Recover Hidden Windows   -> recover orphaned hidden windows (fallback)
        Help                     -> built-in help window
        Restart                  -> start a new virgo process and hand over state
        Quit                     -> exit and show all windows

Build (32-bit is the Makefile default, use ARCH=64 for 64-bit):

        git clone https://github.com/yisuixinq/virgo.git
        cd virgo
        make CC=gcc ARCH=64

the nerds can build it with

        git clone https://github.com/yisuixinq/virgo.git
        cd virgo
        make

If you do not have gcc/make installed you can change that doing following

1. go to http://msys2.github.io/ and install it according to the instructions there
2. open msys2 shell and install mingw-w64-gcc and make using pacman
3. (on Windows PowerShell use `make CC=gcc ARCH=64`)
