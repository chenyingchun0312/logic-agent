# Building dslab on Windows

`dslab` links libsigrok4DSL from DSView, so building it needs a MinGW UCRT64
toolchain plus glib, libusb and zlib. This document records a build that was
verified on Windows 11 with MSYS2 UCRT64 and GCC 16.2.0.

## 1. Install MSYS2 without the interactive installer

The graphical installer needs an interactive UAC prompt. When it is blocked or
answered too late it exits silently, which looks like "the installer does
nothing". Run the installation from a shell with the confirmations supplied up
front:

```bash
cd /c/Users/<you>/Downloads
./msys2-x86_64-20261120.exe --confirm-command --accept-licenses \
    --accept-messages --root 'C:/msys64' install
```

`--default-answer` cannot be combined with `--accept-messages` (Qt Installer
Framework rejects the pair); use `--accept-messages` as above.

## 2. Bootstrap pacman

```bash
/c/msys64/usr/bin/bash -lc 'pacman-key --init'
/c/msys64/usr/bin/bash -lc 'pacman-key --populate msys2'
```

`pacman-key --populate` can appear to hang for many minutes. It is usually still
importing keys; the 13 core keys land in `C:\msys64\etc\pacman.d\gnupg`. If it
does not return, let it run in the background, and once the keyring is populated
you can continue with `pacman -Sy`.

```bash
/c/msys64/usr/bin/bash -lc 'pacman -Sy --noconfirm'
```

## 3. Install the UCRT64 toolchain

```bash
/c/msys64/usr/bin/bash -lc 'pacman -S --needed --noconfirm \
    mingw-w64-ucrt-x86_64-gcc \
    mingw-w64-ucrt-x86_64-cmake \
    mingw-w64-ucrt-x86_64-ninja \
    mingw-w64-ucrt-x86_64-pkgconf \
    mingw-w64-ucrt-x86_64-glib2 \
    mingw-w64-ucrt-x86_64-libusb \
    mingw-w64-ucrt-x86_64-zlib'
```

Check it:

```bash
export PATH="/c/msys64/ucrt64/bin:$PATH"
gcc --version | head -1
pkg-config --exists glib-2.0 libusb-1.0 zlib && echo "deps ok"
```

## 4. Provide the DSView source tree

`scripts/build.ps1` expects DSView at `.deps/dsview` pinned to the commit in
`deps.json`. When GitHub is unreachable, clone a local DSView checkout instead:

```bash
cd /d/01_Code/github/logic-agent
git clone --no-hardlinks /d/01_Code/github/DSView .deps/dsview
cd .deps/dsview
git checkout 03131dd261f08f84262c0172fd051b16cc3bb586
cd ../..
git -C .deps/dsview apply --whitespace=nowarn patches/dsview-v1.3.2-dslab.patch
```

The patch only touches `libsigrok4DSL/hardware/DSL/dslogic.c`; it disables the
firmware upload that the scan path would otherwise attempt.

## 5. Configure and build

```bash
export PATH="/c/msys64/ucrt64/bin:$PATH"
cmake -S dslab -B dslab/build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DDSVIEW_ROOT=D:/01_Code/github/logic-agent/.deps/dsview
cmake --build dslab/build
```

Two pointer-cast warnings from `libsigrok4DSL/lib_main.c` are pre-existing
upstream code and not caused by the dslab sources.

## 6. Make the executable run

A freshly built `dslab.exe` starts and immediately dies with
`0xC0000135` (`STATUS_DLL_NOT_FOUND`) outside an MSYS2 shell, because it needs
the UCRT64 runtime DLLs. Either run it from an MSYS2 shell with `ucrt64/bin` on
`PATH`, or copy the DLLs next to the binary:

```bash
cp /c/msys64/ucrt64/bin/*.dll dslab/build/
```

`scripts/build.ps1` performs this collection automatically by walking the
import table with `objdump`.

## 7. Smoke test

```bash
cd dslab/build
./dslab.exe doctor --json
./dslab.exe capabilities --json
./dslab.exe capture once --channels D0 --rate 1M --duration 2ms --json \
    --out ../../captures/_smoke
```

`capabilities` reports `channel_modes` for the operation mode currently in
force: stream offers 16/12/6/3 channel modes up to 20/25/50/100 MHz, buffer
offers 16/8/4 up to 100/200/400 MHz. Pass `--operation buffer` to `capabilities`
to list the buffer family.

## Common pitfalls

- **`-1073741515` / `0xC0000135` on start**: missing UCRT64 DLLs, see step 6.
- **`cannot open VCD` or a capture that never finishes**: another program holds
  the device. DSView in particular must be closed, otherwise `LIBUSB_ERROR_ACCESS`
  is reported on scan.
- **A channel mode from the wrong family is accepted**: the driver's
  `SR_CONF_CHANNEL_MODE` setter does not check the stream flag, so always pick
  the mode with the matching `--operation`.
- **Samplerate changes after switching channel mode**: the driver re-clamps the
  advertised rate window per channel mode; re-query `capabilities` after a mode
  change instead of caching the earlier list.
