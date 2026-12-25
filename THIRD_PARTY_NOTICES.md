# Third-Party Notices & Process Boundary Statement

## 1. MacDock Core Software (`MacDock.exe`, `MacDockIsland.exe`, `MacDock-Setup-*-x64.exe`, `MacDock-Uninstall.exe`)
- **Copyright**: (c) 2025-2026 `爱运动的Cc`
- **License**: MIT License (see `LICENSE`)
- **Linkage**: Pure native C++20 linked solely against Microsoft Windows SDK system libraries (`d3d11`, `d2d1`, `dwrite`, `dwmapi`, `dcomp`, `user32`, `shell32`, `bcrypt`, etc.) and the Microsoft Visual C++ Runtime (`/MT`). Neither `MacDock.exe` nor `MacDockIsland.exe` links statically or dynamically against any GPL or LGPL library.
- **Embedded Installer ZIP Engine (`miniz v3.0.2`)**: `MacDock-Setup-*-x64.exe` statically embeds [miniz](https://github.com/richgel999/miniz) (`third_party/miniz/miniz.c`, MIT License — Copyright 2010–2014 Rich Geldreich, Tenacious Software LLC, RAD Game Tools, and Valve Software; full text bundled at `licenses\miniz_LICENSE.txt` and `third_party/miniz/LICENSE`) for zero-subprocess, pure-memory synchronous payload extraction.

---

## 2. Standalone Out-of-Process Helper Tools (Mere Aggregation)
For optional wireless screen mirroring convenience, the official installer bundles two unmodified/standalone command-line helper directories under `tools\`. When invoked by the user, MacDock launches these standalone executables strictly as separate operating-system processes (`CreateProcessW`) with standard command-line arguments and communicates over standard OS process/window boundaries:

### A. `tools\AndroidMirror\` (Android / HarmonyOS Wireless & USB Screen Mirroring)
- **scrcpy** — Apache License 2.0 (`tools\AndroidMirror\LICENSE.txt`, Corresponding Source: <https://github.com/Genymobile/scrcpy>)
- **Android Platform Tools (`adb.exe`, `AdbWinApi.dll`, `AdbWinUsbApi.dll`)** — Apache License 2.0 (<https://android.googlesource.com/platform/packages/modules/adb>)
- **SDL3 (`SDL3.dll`)** — zlib License (<https://github.com/libsdl-org/SDL>, zlib notice: software provided "as-is" without warranty; origin not misrepresented)
- **FFmpeg runtime libraries (`avcodec`, `avformat`, `avutil`, `swresample`, v9.0.2)** — GNU Lesser General Public License v2.1+ (LGPL-2.1+, full text at `tools\AndroidMirror\LGPL-2.1.txt` / `tools\MirrorDock\licenses\ffmpeg_lgpl-2.1.txt`; Corresponding Source: <https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz> / <https://github.com/FFmpeg/FFmpeg>)
- **libusb (`libusb-1.0.dll`)** — GNU Lesser General Public License v2.1+ (LGPL-2.1+, full text at `tools\AndroidMirror\LGPL-2.1.txt`; Corresponding Source: <https://github.com/libusb/libusb>)

### B. `tools\MirrorDock\` (AirPlay / iOS Screen Mirroring Helper)
Full license texts for every component in `tools\MirrorDock\` are distributed alongside the binary in `tools\MirrorDock\licenses\`:
- **MirrorDock / UxPlay (`uxplay_gpl-3.0.txt`, `uxplay_native_engine_mit.txt`, `playfair.txt`)** — GNU General Public License v3.0 & accompanying MIT/PlayFair notices (standalone executable `mirror_dock.exe` v1.12.0, executed in an isolated process; Corresponding Source: <https://github.com/bestkakkoii/MirrorDock/releases/tag/v1.12.0> and upstream UxPlay <https://github.com/FDH2/UxPlay>)
- **FFmpeg (`ffmpeg_lgpl-2.1.txt`, v9.0.2)** — LGPL-2.1+ (Corresponding Source: <https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz>)
- **libplist (`libplist_lgpl-2.1.txt`)** — LGPL-2.1+ (Corresponding Source: <https://github.com/libimobiledevice/libplist>)
- **OpenSSL (`openssl_apache-2.0.txt`)** — Apache License 2.0 (<https://github.com/openssl/openssl>)
- **LLVM libc++ (`llvm_libcxx_apache-2.0-with-llvm-exception.txt`)** — Apache-2.0 WITH LLVM-exception
- **llhttp / winpthreads (`llhttp_mit.txt`, `winpthreads_mit.txt`)** — MIT License

## Liquid Glass UI — native rendering adaptation

Source: https://github.com/bilalgursen/liquid-glass/tree/ce60ac1563d41a28db965233eeb793e6608b7774/src/components/liquid-glass

Native C++ adaptation of the lens shading and damped motion in engine.ts, Switch.tsx and RangeSlider.tsx. No React runtime is bundled.

MIT License

Copyright (c) 2026 Bilal Abdullah Gürşen

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.


## Veyrell 0.8.0

Native adaptations of commands, profiles, shelf, timer, Dock editing and press feedback.

MIT License

Copyright (c) 2026 Veyrell contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.

This notice covers the original Veyrell source. Third-party software
is governed by its own license. No trademark rights are granted. Veyrell
is independent and is not affiliated with or endorsed by Apple or Microsoft.


The damped spring in ui/spring.js is adapted from the following project.
https://github.com/bilalgursen/liquid-glass/blob/eb79ea775ff7f099145a2731c4468dc756337fbf/src/components/liquid-glass/controls/glass/physics.ts

MIT License

Copyright (c) 2026 Bilal Abdullah Gürşen

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

