# Remote Debugger

A Windows remote debugger for the ORPHEUS server. It requires the server's
`Made-In_haven` branch with the remote debugger enabled.

- **Overlay.** Run `launcher.exe` to load the debugger into the game. Set game
  arguments, DLL paths and viewer resources in `launcher.ini`. The launcher creates
  a template if the file is missing. Run `launcher.exe --check` to verify paths and
  executable architecture before starting. Keep the INI beside the overlay DLL
  for attach mode.
- **Standalone window.** Run `remote_debugger.exe` and connect to the server from
  its own window. The debugger reads viewer settings from the INI beside it.

Set `[viewer] ui_scale` in the INI to adjust text size in either mode. The default
is `1.5` times the Windows DPI scale. Restart the debugger to apply changes.

Right-click graph nodes and variables to name them. Names are saved as readable
UTF-8 in `statescript_annotations.json` beside the debugger. The overlay's **F2**
key toggles a transparent background. Game input remains active while using the
overlay.

In the overlay, **Camera Capture > Show actor positions in the world** marks where the
server places each actor in the first match. It finds the camera by itself; the
two-pose capture is not needed. The server address and port come from the Debugger tab.

If startup reports `Could not locate resources`, move the launcher and its
configuration to another folder and retry. Update any relative paths in the INI
if their locations changed.

## Build

Use a Windows x64 C++20 toolchain, CMake and Protobuf **37.1** with
`libprotobuf-lite`. Point `CMAKE_PREFIX_PATH` at the Protobuf install prefix.

~~~powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="path/to/protobuf-install"
cmake --build build --config Release --target package_release
~~~

The package is staged in `build/release`. It includes the launcher, standalone
debugger, overlay DLL, example INI and node labels. Supply any relay DLL your
server setup requires separately.
