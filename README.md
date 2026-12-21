Download the `.zip` from the [latest release](https://github.com/project-slippi/Nintendont/releases/latest)

## Nintendont Slippi
This is a fork of [FIX94/Nintendont](https://github.com/FIX94/Nintendont) specifically
used for supporting Project Slippi.

## Users
See [README.md](https://github.com/FIX94/Nintendont/blob/master/README.md) for standard Nintendont if you're new to Nintendont.

### Replays
See documentation in [SLIPPI.md](SLIPPI.md) for more information.

### Kadano's Wii softmodding guide
I recommend using [Kadano's guide](https://docs.google.com/document/d/1iaPI7Mb5fCzsLLLuEeQuR9-BeR8AOwvHyU-FM8GKmEs) if you're new to Wii homebrew. Many guides in the wild are out of date or weren't very good to begin with.

### Installation Summary
1. Download the `.zip` from the [latest release](https://github.com/project-slippi/Nintendont/releases/latest). Unzip to the root of your SD card such that `boot.dol`, `meta.xml`, and `icon.png` all end up under `/apps/Nintendont Melee`.
2. Copy your vanilla Melee (NTSC 1.02) ISO (as well as any special versions like [Training Mode](https://www.patreon.com/UnclePunch)) to `/games/`.
3. Combine with [Priiloader](http://wiibrew.org/wiki/Priiloader) and [Nintendont Forwarder for Priiloader](https://github.com/jmlee337/Nintendont-Forwarder-for-Priiloader) to autoboot from power-on to Nintendont.
4. Turn on autoboot in Nintendont settings to autoboot all the way to Melee.

## Developers
See [README.md](https://github.com/FIX94/Nintendont/blob/master/README.md) for standard Nintendont if you're new to Nintendont.

### Build Requirements
You will need to install part of the devkitPro toolchain to build Nintendont. Visit [the getting started page](https://devkitpro.org/wiki/Getting_Started) and find the instructions for your system. I recommend installing GBA, Wii, and GC packages. GBA is required to get `devkitARM` which isn't provided in the others. You effectively need `devkitARM` `devkitPPC` and `libogc`.

### Building with Docker
We maintain a docker image for building on CI which can also be used for building locally without the need to install devkitPro. Simply run `docker run --volume=${PWD}:/work --workdir=/work nikhilnarayana/devkitpro-slippi make` from the root repo directory.

### Building on Windows
To build on windows, you need to run the `Incremental Build.bat` file in the Nintendont root.

### Troubleshooting
libwinpthread-1.dll error:
```
make -C multidol
make[1]: Entering directory '../Nintendont/multidol'
 ASSEMBLE    crt0.S
 COMPILE     cache.c
 COMPILE     main.c
 COMPILE     global.c
 COMPILE     apploader.c
 COMPILE     dip.c
 COMPILE     utils.c
 LINK        multidol_ldr.elf
collect2.exe: error: ld returned 53 exit status
make[1]: *** [Makefile:44: multidol_ldr.elf] Error 1
make[1]: Leaving directory '../Nintendont/multidol'
make: *** [Makefile:34: multidol] Error 2
```
For some reason the devkitPro installer might not install things correctly. In order to fix the above error, you will need to go to your `devkitPPC/bin` directory, grab the file called `libwinpthread-1.dll`, and copy it to `devkitPPC/powerpc-eabi/bin/`, this should fix the issue.

### Storage & FatFs Thread-Safety Constraints
FatFs is built with `_FS_REENTRANT = 0` (`fatfs/ffconf.h`), which allows concurrent access across *separate* volumes (`sd:` main drive vs. `usb:` secondary replay drive), **except** that Nintendont's UTF-8 path wrapper (`fatfs/ff_utf8.c`: `f_open_char`, `f_mkdir_char`, `f_opendir_char`, `f_mount_char`) converts paths using a single shared, non-reentrant `static union tmpwchar` buffer.

This is safe under the standard Slippi runtime configuration because `SlippiHandlerThread` (priority `0x40`) is the **only** thread calling `f_*_char()` after boot:
- **ISO/CISO disc images (`kernel/ISO.c`):** `GameFile` is opened once during boot before `SlippiFileWriterInit()`; at runtime `DIReadThread` (priority `0x78`) only calls `f_lseek` and `f_read`.
- **Separate replay volume:** Replays (`/Slippi`), compressed spools (`/slpz`), and FTP queue markers (`/ftpq`) target the secondary drive exclusively from `SlippiHandlerThread`.
- **Main-drive runtime writers disabled:** Memory card emulation (`NIN_CFG_MEMCARDEMU`), kernel SD debug logging (`NIN_CFG_LOG`), and per-frame lag CSV dumps (`SLIPPI_LAG_CSV=0`) are all off by default.

Do **not** enable any of the following alongside `SlippiHandlerThread` without first making `char_to_wchar()` use a caller/stack-local buffer (or adding synchronization):
1. **Memory Card Emulation (`NIN_CFG_MEMCARDEMU=1`):** `GCNCard_Save()` on `_main` (`0x50`) calls `f_open_main_drive()` and can preempt `SlippiHandlerThread` (`0x40`) mid-conversion.
2. **Extracted FST game directories (`kernel/FST.c`):** `DIReadThread` (`0x78`) calls `f_open_main_drive()` on asset loads and can preempt `SlippiHandlerThread` (`0x40`).
3. **Kernel SD logging (`NIN_CFG_LOG=1`) or lag CSV dumps (`SLIPPI_LAG_CSV=1`):** Both perform post-boot FatFs path/write operations from higher-priority threads.
