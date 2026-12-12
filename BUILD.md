# Build Instructions

## Table of Contents

- [Windows](#windows)
- [Linux](#linux)
   - [Dependencies](#dependencies)
      - [For Arch and derivatives:](#for-arch-and-derivatives)
      - [For Debian, Ubuntu and derivatives](#for-debian-ubuntu-and-derivatives)
      - [For Fedora and derivatives:](#for-fedora-and-derivatives)
   - [Build Cemu](#build-cemu)
      - [CMake and Clang](#cmake-and-clang)
      - [GCC](#gcc)
      - [Debug Build](#debug-build)
      - [Troubleshooting Steps](#troubleshooting-steps)
         - [Compiling Errors](#compiling-errors)
         - [Building Errors](#building-errors)
- [macOS](#macos)
   - [Installing brew](#installing-brew)
   - [Installing Tool Dependencies](#installing-tool-dependencies)
   - [Installing Library Dependencies](#installing-library-dependencies)
   - [Build Cemu using CMake](#build-cemu-using-cmake)
- [FreeBSD](#freebsd)
	- [Installing Dependencies](#installing-dependencies)
	- [Build Cemu on BSD with CMake](#build-cemu-on-bsd-with-cmake)
- [Updating Cemu and source code](#updating-cemu-and-source-code)

## Windows

Prerequisites:
- git
- A recent version of Visual Studio 2022 with the following additional components:
   - C++ CMake tools for Windows
   - Windows 10/11 SDK

Instructions for Visual Studio 2022:

1. Run `git clone --recursive https://github.com/BetaZay/Cemu.git` to get this fork.
2. Open the newly created Cemu directory in Visual Studio using the "Open a local folder" option
3. In the menu select Project -> Configure CMake. Wait until it is done, this may take a long time
4. You can now build, run and debug Cemu

Any other IDE should also work as long as it has CMake and MSVC support. CLion and Visual Studio Code have been confirmed to work.

### Physical GamePad on Windows

Cemu builds the bundled Windows AppHook client from `dependencies/barista-apphook`
with its own MSVC runtime.

Start a GamePad session in the installed Barista app. In Cemu, open **Options →
General settings → Barista** and select **Enable Barista GamePad bridge**. This
tab shows the connection and whether Cemu is receiving input reports. Windows
discovers the endpoint automatically.

For a fresh Cemu profile, open **Options → Input settings**. Set Controller 1's
emulated controller to **Wii U GamePad**, then add **Wii U GamePad 1** from the
**WiiUGamePad** API. Cemu shows its logo on the physical pad while idle and
sends the title's GamePad screen when it runs. **Settings → Use motion** is on
by default for this input device. Games receive its gyroscope and accelerometer
through the emulated Wii U GamePad.

On Windows and Linux, games that open a Wii U text entry form can use
Barista's touch keyboard. Start a session with GamePad video and enable the
bridge before the game opens the form. Tap **Done** or press **+** to submit.
**Cancel** or **HOME** returns to Cemu's keyboard without confirming the form.
Typing locally also dismisses the GamePad prompt. If Barista is busy or
disconnects, continue on the computer. Both input forms and keyboard-only
prompts support the GamePad. For keyboard-only prompts Cemu writes the
confirmed text to the game's receiver and notifies it once on submission.
Local editing still delivers individual changes.

Open the game's amiibo screen and hold the figure against the GamePad's NFC reader.
Cemu starts the reader when the game requests detection and renews a timed-out
scan while the game is still waiting. Keep the same figure on the reader until
the game confirms its save. Barista reads the written data back before Cemu
reports success. This requires an active AppHook connection and a Barista service
and GamePad backend with NFC write support. Older scan-only backends can still
read figures. **NFC → Retry physical amiibo scan** retries a failed read.

For a local Vulkan timing run, set `CEMU_BARISTA_CAPTURE_TIMING=1` before
launch. The portable profile's `log.txt` reports capture times and gaps between
frame submissions. It also records incoming GX2, OSScreen, or keyboard frame
spacing before capture, with counts for eligible, rate-limited, and disconnected
frames. These source records continue while an active title produces frames
with the AppHook disconnected. Each connection change observed at a source
frame appears immediately in the log.

Add `CEMU_BARISTA_COMPARE_CAPTURE=1` to time the first 120
packed 10-bit frames through synchronous capture before switching to asynchronous
readback. For a codec comparison, set `CEMU_BARISTA_SAMPLE_RGB` to a new local
file path. After eight seconds of asynchronous capture, Cemu writes four
consecutive RGB24 frames to that file and logs each frame's dimensions.

## Linux

To compile Cemu, a recent enough compiler and STL with C++20 support is required! Clang-15 or higher is what we recommend.

### Dependencies

#### For Arch and derivatives:
`sudo pacman -S --needed base-devel bluez-libs clang cmake dbus freeglut git glm gtk3 libgcrypt libpulse libsecret linux-headers llvm nasm ninja systemd unzip zip`

#### For Debian, Ubuntu and derivatives:
`sudo apt install -y cmake curl clang-15 freeglut3-dev git libbluetooth-dev libdbus-1-dev libgcrypt20-dev libglm-dev libgtk-3-dev libpulse-dev libsecret-1-dev libsystemd-dev libtool nasm ninja-build`

You may also need to install `libusb-1.0-0-dev` as a workaround for an issue with the vcpkg hidapi package.

At Step 3 in [Build Cemu using cmake and clang](#build-cemu-using-cmake-and-clang), use the following command instead:
   `cmake -S . -B build -DCMAKE_BUILD_TYPE=release -DCMAKE_C_COMPILER=/usr/bin/clang-15 -DCMAKE_CXX_COMPILER=/usr/bin/clang++-15 -G Ninja -DCMAKE_MAKE_PROGRAM=/usr/bin/ninja`

#### For Fedora and derivatives:
`sudo dnf install bluez-libs-devel clang cmake cubeb-devel dbus-devel freeglut-devel git glm-devel gtk3-devel kernel-headers libgcrypt-devel libsecret-devel libtool libusb1-devel llvm nasm ninja-build perl-core systemd-devel wayland-protocols-devel zlib-devel zlib-static`

### Build Cemu

#### CMake and Clang

```
git clone --recursive https://github.com/cemu-project/Cemu
cd Cemu
cmake -S . -B build -DCMAKE_BUILD_TYPE=release -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -G Ninja
cmake --build build
```

#### Physical GamePad through drcd (Linux)

Pair the GamePad in Barista. In Cemu's Input settings, select **WiiUGamePad**
and enable **Use motion** for the physical pad. Cemu runs as the desktop user
and connects to `/run/barista/media-<uid>.sock` by default.
`BARISTA_MUG_SOCKET` can override the media endpoint for development.

With a Barista backend that supports NFC over AppHook, start the paired GamePad
session in Barista or Cemu. In Cemu, enable the bridge under **Options → General
settings → Barista**. Open the game's amiibo screen and hold the figure against
the reader. Cemu starts scanning when the game asks. For saves, keep the same
figure in place until the game confirms the write. **NFC → Retry physical amiibo
scan** retries a failed read.

To start the session in Cemu, select **Start GamePad session…** and choose the
wireless adapter you paired with. Cemu can also use the D-Bus NFC interface
with backends that only expose NFC to the session owner. Closing General settings
keeps the session running. **Stop GamePad session**, disabling the bridge, or
exiting Cemu releases a session started by Cemu.

You can also start a paired GamePad session and launch a game from the terminal.
Replace `wlan1` with the adapter paired in Barista. Cemu enables the default
bridge for this invocation and releases the session on exit.

```sh
./bin/Cemu_release --barista-interface wlan1 -g "/path/to/Smash.wua"
```

The NFC regression test uses an isolated D-Bus and a simulated Barista service.
It requires `dbus-run-session`, Python D-Bus bindings, and PyGObject
(`dbus-daemon python3-dbus python3-gi` on Debian and Ubuntu).

```sh
cmake --build build --target CemuBaristaLinuxNfcTests
/usr/bin/python3 src/Common/test_barista_linux_nfc.py ./build/src/Common/CemuBaristaLinuxNfcTests
```

The Linux AppHook test uses a local peer to check motion, NFC, reconnects
and keyboard prompts. It covers UTF-16 limits, submission, cancellation,
busy replies and stale results. Run these commands from the Cemu checkout.

```sh
cmake --build build --target CemuBaristaAppHookMotionTests
./build/src/Common/CemuBaristaAppHookMotionTests
```

For a physical GamePad color-transition diagnostic, close any running Cemu and
start it from the workspace root with:

```sh
env BARISTA_APPHOOK_COLOR_TEST=1 ./Cemu/bin/Cemu_debug
```

No game is needed. This replaces only the physical GamePad's bridge source,
not the desktop window, with a silent 32-second repeating sequence: black,
red/green/blue/white cuts, black/color fades, a detailed colored checker pattern,
and cuts/fades between that pattern and black/red. Hard cuts are two seconds
apart; this still contains full-screen brightness/color changes. After an IPC
connection/reconnection, ten seconds of black precede the sequence. Cemu's log
records cycle, phase, source-relative microseconds and Unix microseconds for PC
capture correlation; these are source-generation
times, not on-air timestamps. Frames are generated at approximately 59.94Hz,
without a backlog of missed frames.

Keep the existing drcd capture/MCS test running in another terminal. For example,
from `Barista`:

```sh
sudo python scripts/test-wifi-rate.py 5 /tmp/drcd-cemu-colors.pcap --baseline-seconds 5 --seconds 120
```

The lead-in is relative to local IPC, not GamePad readiness. Judge complete cycles
after `mcs5_start`. No Mac capture is required. This mode does not force IDRs or
change drcd's encoder, TSF, PCM packetization or recovery settings; it establishes
a repeatable baseline before any keyframe-policy comparison. Game audio and game
scanout are suppressed in diagnostic mode. Restart Cemu without
`BARISTA_APPHOOK_COLOR_TEST` to restore normal logo/game output.

Offline pattern checks:

```sh
cmake --build Cemu/build --target CemuBaristaAppHookColorTestTests --parallel 4
./Cemu/build/src/Common/CemuBaristaAppHookColorTestTests
```

#### GCC

If you are building using GCC, make sure you have g++ installed:
- Installation for Arch and derivatives: `sudo pacman -S gcc`
- Installation for Debian, Ubuntu and derivatives: `sudo apt install g++`
- Installation for Fedora and derivatives: `sudo dnf install gcc-c++`

```
git clone --recursive https://github.com/cemu-project/Cemu
cd Cemu
cmake -S . -B build -DCMAKE_BUILD_TYPE=release -DCMAKE_C_COMPILER=/usr/bin/gcc -DCMAKE_CXX_COMPILER=/usr/bin/g++ -G Ninja
cmake --build build
```

#### Debug Build

```
git clone --recursive https://github.com/cemu-project/Cemu
cd Cemu
cmake -S . -B build -DCMAKE_BUILD_TYPE=debug -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -G Ninja
cmake --build build
```

If you are using GCC, replace `cmake -S . -B build -DCMAKE_BUILD_TYPE=debug -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ -G Ninja` with `cmake -S . -B build -DCMAKE_BUILD_TYPE=debug -DCMAKE_C_COMPILER=/usr/bin/gcc -DCMAKE_CXX_COMPILER=/usr/bin/g++ -G Ninja`

#### Troubleshooting Steps

##### Compiling Errors

This section refers to running `cmake -S...` (truncated).

* `vcpkg install failed`
   * Run the following in the root directory and try running the command again (don't forget to change directories afterwards):
      * `cd dependencies/vcpkg && git fetch --unshallow`
* `Please ensure you're using the latest port files with git pull and vcpkg update.`
   * Either:
      * Update vcpkg by running by the following command:
         * `git submodule update --remote dependencies/vcpkg`
      * If you are sure vcpkg is up to date, check the following logs:
         * `Cemu/dependencies/vcpkg/buildtrees/wxwidgets/config-x64-linux-out.log`
         * `Cemu/dependencies/vcpkg/buildtrees/libsystemd/config-x64-linux-dbg-meson-log.txt.log`
         * `Cemu/dependencies/vcpkg/buildtrees/libsystemd/config-x64-linux-dbg-out.log`
* Not able to find Ninja.
   * Add the following and try running the command again:
      * `-DCMAKE_MAKE_PROGRAM=/usr/bin/ninja`
* Compiling failed during the boost-build dependency.
   * It means you don't have a working/good standard library installation. Check the integrity of your system headers and making sure that C++ related packages are installed and intact.
* Compiling failed during rebuild after `git pull` with an error that mentions RPATH
   * Add the following and try running the command again:
      * `-DCMAKE_BUILD_WITH_INSTALL_RPATH=ON`
* Environment variable `VCPKG_FORCE_SYSTEM_BINARIES` must be set.
   * Execute the folowing and then try running the command again:
      * `export VCPKG_FORCE_SYSTEM_BINARIES=1`
* If you are getting a random error, read the [package-name-and-platform]-out.log and [package-name-and-platform]-err.log for the actual reason to see if you might be lacking the headers from a dependency.


If you are getting a different error than any of the errors listed above, you may either open an issue in this repo or try using [GCC](#gcc). Make sure your standard library and compilers are updated since Cemu uses a lot of modern features!


##### Building Errors

This section refers to running `cmake --build build`.

* `main.cpp.o: in function 'std::__cxx11::basic_string...`
   * You likely are experiencing a clang-14 issue. This can only be fixed by either lowering the clang version or using GCC, see [GCC](#gcc).
* `fatal error: 'span' file not found`
   *  You're either missing `libstdc++` or are using a version that's too old. Install at least v10 with your package manager, eg `sudo apt install libstdc++-10-dev`. See [#644](https://github.com/cemu-project/Cemu/issues/644).
* `undefined libdecor_xx`
   * You are likely experiencing an issue with sdl2 package that comes with vcpkg. Delete sdl2 from vcpkg.json in source file and recompile.

If you are getting a different error than any of the errors listed above, you may either open an issue in this repo or try using [GCC](#gcc). Make sure your standard library and compilers are updated since Cemu uses a lot of modern features!

## macOS

To compile Cemu, a recent enough compiler and STL with C++20 support is required! LLVM 13 and below
don't support the C++20 feature set required, so either install LLVM from Homebrew or make sure that
you have a recent enough version of Xcode. Xcode 15 is known to work.

### Installing brew

To install the dependencies required to build Cemu, you will need to install Homebrew package manager first. You can do this by running the following command in your terminal:

1. `/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"`
2. Set up the Homebrew shell environment:
   - **On an Apple Silicon Mac:** eval `"$(/opt/homebrew/bin/brew shellenv)"`
   - **On an Intel Mac:** `eval "$(/usr/local/Homebrew/bin/brew shellenv)"`

### Dependencies

The following dependencies are required. You can install them using Homebrew with the following command:

`brew install automake boost cmake git libtool nasm ninja pkgconf`

### MoltenVK

Cemu uses the MoltenVK library to provide Vulkan support on macOS. While available on Brew, Cemu requires the "privateapi" version of MoltenVK, which is not available on Brew. To install the required version, follow the instructions below:

1. `curl -L -O https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.1/MoltenVK-macos-privateapi.tar`
1. `tar xf MoltenVK-macos-privateapi.tar`
1. Create a directory for the MoltenVK dylib if it doesn't already exist:
   - **On an Apple Silicon Mac:** `sudo mkdir -p /opt/homebrew/lib`
   - **On an Intel Mac:** `sudo mkdir -p /usr/local/lib/`
1. Copy the MoltenVK dylib to your system library directory:
   - **On an Apple Silicon Mac:** `sudo cp MoltenVK/lib/libMoltenVK.dylib /opt/homebrew/lib/`
   - **On an Intel Mac:** `sudo cp MoltenVK/lib/libMoltenVK.dylib /usr/local/lib/`

Alternatively, you can use the non-privateapi version of MoltenVK, but you may encounter some rendering issues due to the lack of logicOp support. If you want to go this route, simply install MoltenVK from Brew with `brew install molten-vk` and skip the steps above.

### Build Cemu using CMake

1. `git clone --recursive https://github.com/cemu-project/Cemu`
2. `cd Cemu`
3. `cmake -S . -B build -DCMAKE_BUILD_TYPE=release -G Ninja`
4. `cmake --build build`
5. You should now have a Cemu executable file in the /bin folder, which you can run using `./bin/Cemu_release`.

#### Creating an app bundle
- If you want to create an app bundle instead of a raw executable, append the following flag to the command in step 3:
   - `-DMACOS_BUNDLE=ON`

#### Troubleshooting steps
- If step 3 gives you an error about not being able to find ninja, try appending the following to the command and try again:
   - **On an Apple Silicon Mac:** `-DCMAKE_MAKE_PROGRAM=/opt/homebrew/bin/ninja`
   - **On an Intel Mac:** `-DCMAKE_MAKE_PROGRAM=/usr/local/bin/ninja`

## FreeBSD

The following instructions to build Cemu on FreeBSD are experimental. Some features available on other platforms are not available on FreeBSD (discord rich presence, bluetooth/support for actual Wii U controllers, auto-updates, etc.)

To compile Cemu, a recent enough compiler and STL with C++20 support is required! Clang-15 or higher is what we recommend. Any version of FreeBSD 13.3-RELEASE or higher comes bundled with LLVM > version 15 as part of the base system. However, if for whatever reason your system lacks a recent version of LLVM you can install one by executing:

`sudo pkg install llvm15`

Or a higher version as desired.

### Installing Dependencies

`sudo pkg install boost-libs cmake-core curl glslang gtk3 libzip ninja png pkgconf pugixml rapidjson sdl2 wayland wayland-protocols wx32-gtk3 xorg zstd`

### Build Cemu on BSD with CMake

```
git clone --recursive https://github.com/cemu-project/Cemu
cd Cemu
cmake -B build -DCMAKE_BUILD_TYPE=release -DENABLE_BLUEZ=OFF -DENABLE_DISCORD_RPC=OFF -DENABLE_FERAL_GAMEMODE=OFF -DENABLE_HIDAPI=OFF -DENABLE_VCPKG=OFF -G Ninja
cmake --build build

cd build && ninja install
```

You should now have a Cemu executable file in the /bin folder, which you can run using `./bin/Cemu_release`.

## Updating Cemu and source code
1. To update your Cemu local repository, use the command `git pull --recurse-submodules` (run this command on the Cemu root).
    - This should update your local copy of Cemu and all of its dependencies.
2. Then, you can rebuild Cemu using the steps listed above, according to whether you use Linux or Windows.

If CMake complains about Cemu already being compiled or another similar error, try deleting the `CMakeCache.txt` file inside the `build` folder and retry building.

## CMake configure flags
Some flags can be passed during CMake configure to customise which features are enabled on build.

Example usage: `cmake -S . -B build -DCMAKE_BUILD_TYPE=release -DENABLE_SDL=ON -DENABLE_VULKAN=OFF`

### All platforms
| Flag               |   | Description                                                                 | Default | Note               |
|--------------------|:--|-----------------------------------------------------------------------------|---------|--------------------|
| ALLOW_PORTABLE     |   | Allow Cemu to use the `portable` directory to store configs and data        | ON      |                    |
| CEMU_CXX_FLAGS     |   | Flags passed straight to the compiler, e.g. `-march=native`, `-Wall`, `/W3` | ""      |                    |
| ENABLE_CUBEB       |   | Enable cubeb audio backend                                                  | ON      |                    |
| ENABLE_DISCORD_RPC |   | Enable Discord Rich presence support                                        | ON      |                    |
| ENABLE_OPENGL      |   | Enable OpenGL graphics backend                                              | ON      |                    |
| ENABLE_HIDAPI      |   | Enable HIDAPI (used for Wiimote controller API)                             | ON      |                    |
| ENABLE_SDL         |   | Enable SDLController controller API                                         | ON      |                    |
| ENABLE_VCPKG       |   | Use VCPKG package manager to obtain dependencies                            | ON      |                    |
| ENABLE_VULKAN      |   | Enable the Vulkan graphics backend                                          | ON      |                    |
| ENABLE_WXWIDGETS   |   | Enable wxWidgets UI                                                         | ON      | Currently required |
| ENABLE_LIBUSB      |   | Enable libusb                                                               | ON      |                    |

### Windows
| Flag               | Description                       | Default | Note               |
|--------------------|-----------------------------------|---------|--------------------|
| ENABLE_DIRECTAUDIO | Enable DirectAudio audio backend  | ON      | Currently required |
| ENABLE_DIRECTINPUT | Enable DirectInput controller API | ON      | Currently required |
| ENABLE_XAUDIO      | Enable XAudio audio backend       | ON      |                    |
| ENABLE_XINPUT      | Enable XInput controller API      | ON      |                    |

### Linux
| Flag                  | Description                                        | Default |
|-----------------------|----------------------------------------------------|---------|
| ENABLE_BLUEZ          | Build with Bluez (used for Wiimote controller API) | ON      |
| ENABLE_FERAL_GAMEMODE | Enable Feral Interactive GameMode support          | ON      |
| ENABLE_WAYLAND        | Enable Wayland support                             | ON      |

### macOS
| Flag         | Description                                    | Default |
|--------------|------------------------------------------------|---------|
| MACOS_BUNDLE | MacOS executable will be an application bundle | OFF     |
