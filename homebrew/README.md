## Native Homebrew Launcher (hblauncher)

hblauncher is a native Linux application launcher for THE A1200, allowing users to run homebrew applications directly on the hardware while retaining access to the original Amiga carousel.

### Features

- Native framebuffer rendering.
- Built-in keyboard navigation.
- Independent USB mounting and application discovery.
- Homebrew application titles and descriptions.
- USB insertion after startup and manual refresh.
- Persistent installation to NAND.
- Automatic startup into hblauncher.
- Return to the original Amiga carousel.
- No replacement of the original carousel or firmware binaries.
- Switch between Homebrew Launcher and the stock carousel without rebooting.
- Return to Homebrew Launcher through stock USB Media Access.
- Preserve stock USB media and WHDLoad functionality.

### Download

Precompiled ARMhf binaries will be available through [GitHub Releases](https://github.com/kougyokugentou/A1200/releases).

A Buildroot development environment is not required to install or use hblauncher.

### USB Preparation

Prepare a USB drive using an MBR partition table and either exFAT or FAT32.

Extract the release archive to the root of the USB drive.

The resulting directory structure should resemble:

```text
USB_ROOT/
├── hblauncher
├── hbsupervisor
├── S99zz-hblauncher
├── Programs/
│   └── Return to Homebrew.adf
└── homebrew/
    └── fb-test/
        ├── launch
        ├── args.txt
        └── metadata.ini
```

### Installation

Root access is required. Ensure that a verified NAND backup has been created before proceeding.

Insert the USB drive into THE A1200 and allow the stock carousel to detect it.

Connect to THE A1200 via UART and log in as root.

Identify the USB mount point:

```bash
mount | grep /tmp/mnt/
```

The following instructions assume the USB drive is mounted at `/tmp/mnt/usb0`.

Remount the root filesystem as writable and install hblauncher and its startup script:

```bash
(
    set -e
    mount -o remount,rw /
    trap 'sync; mount -o remount,ro /' EXIT

    mkdir -p /usr/local/bin

    cp /tmp/mnt/usb0/hblauncher /usr/local/bin/hblauncher
    cp /tmp/mnt/usb0/hbsupervisor /usr/local/bin/hbsupervisor
    cp /tmp/mnt/usb0/S99zz-hblauncher /etc/init.d/.S99zz-hblauncher

    chmod 755 /usr/local/bin/hblauncher
    chmod 755 /usr/local/bin/hbsupervisor
    chmod 755 /etc/init.d/.S99zz-hblauncher
)
```

Verify that the root filesystem has returned to read-only mode:

```bash
mount | grep /dev/nandb
```

Reboot THE A1200:

```bash
reboot
```

THE A1200 should now start directly into hblauncher.

### Homebrew Applications

Each homebrew application should reside in its own directory under `homebrew/` at the root of the USB drive.

```text
homebrew/
└── application-name/
    ├── launch
    ├── args.txt
    └── metadata.ini
```

| File | Description |
|---|---|
| `launch` | Native ARMhf application executable |
| `args.txt` | Optional command-line arguments |
| `metadata.ini` | Application title and description |

Additional application resources, configuration files and game assets may reside within the application's directory.

#### Application Metadata

Example `metadata.ini`:

```ini
title=Framebuffer Test
description=Native graphics and display restoration test
```

Example `args.txt`:

```text
--draw
```

The title and description are displayed within hblauncher.

### Keyboard Controls

| Key | Action |
|---|---|
| Up | Previous application |
| Down | Next application |
| Enter | Launch selected application |
| F5 | Rescan USB drives and refresh applications |
| Esc | Return to the stock carousel |

USB drives do not need to be present during startup. Insert a USB drive and press F5 to discover available applications.

### Returning to Homebrew

Homebrew Launcher can be accessed again from the
stock carousel without rebooting THE A1200.

1. Press Esc in Homebrew Launcher to return to the
   stock carousel.
2. Open USB Media Access.
3. Navigate to the Programs directory.
4. Select and launch Return to Homebrew.
5. Press Esc in Homebrew Launcher to return to the
   stock carousel again.

The supplied Return to Homebrew.adf acts as a marker
for the native Homebrew supervisor. It is not a
bootable Amiga application.

Normal Amiga applications and WHDLoad titles
continue to operate through Amiberry.

### Filesystem Compatibility

| Partition table | Filesystem | Status |
|---|---|---|
| MBR | exFAT | Tested |
| MBR | FAT32 | Pending hardware verification |
| GPT | Any | Unsupported by hblauncher |

USB drives are mounted read-only with `nosuid`, `nodev`, `noexec` and `noatime` options.

Homebrew executables are staged into temporary storage before execution.

Support for multiple simultaneous USB drives is implemented but pending hardware verification.

### Boot Integration

The Homebrew system consists of three installed components:

| Component | Installation path |
|---|---|
| Homebrew Launcher | `/usr/local/bin/hblauncher` |
| Homebrew Supervisor | `/usr/local/bin/hbsupervisor` |
| Startup script | `/etc/init.d/S99zz-hblauncher` |

The startup script waits for Manhattan to initialize
its framebuffer and input devices before suspending
it and launching hblauncher.

When hblauncher exits, Manhattan is resumed and
hbsupervisor starts monitoring for Return to Homebrew
requests.

The supervisor intercepts the designated Amiberry
session, terminates it, suspends Manhattan and
launches hblauncher. Manhattan is resumed again
when hblauncher exits.

#### Boot Timing

Do not introduce an additional delay between
Manhattan's readiness check and its suspension.

Allowing Manhattan to attempt USB initialization
before the initial Homebrew handoff can prevent
stock USB Media Access from functioning correctly.

#### Diagnostics

Boot and supervisor output can be inspected over UART:

    cat /tmp/hblauncher-boot.log

### Restoring Stock Startup

To disable automatic startup of hblauncher without uninstalling it, connect via UART and execute:

```bash
mount -o remount,rw /
touch /etc/hblauncher.disabled
sync
mount -o remount,ro /
reboot
```

To restore automatic startup of hblauncher:

```bash
mount -o remount,rw /
rm -f /etc/hblauncher.disabled
sync
mount -o remount,ro /
reboot
```

### Building from Source

A configured ARM hard-float Buildroot toolchain is required for compilation.

From the repository root:

```bash
mkdir -p bin

buildroot/output/host/bin/arm-buildroot-linux-gnueabihf-gcc \
    -Wall -Wextra -O2 -static \
    -o bin/hblauncher homebrew/hblauncher.c
```

To compile the Homebrew supervisor:

```bash
buildroot/output/host/bin/arm-buildroot-linux-gnueabihf-gcc \
    -Wall -Wextra -O2 -static \
    -o bin/hbsupervisor homebrew/hbsupervisor.c
```

To compile the framebuffer test application:

```bash
buildroot/output/host/bin/arm-buildroot-linux-gnueabihf-gcc \
    -Wall -Wextra -O2 -static \
    -o bin/fb-test homebrew/fb-test.c
```

The resulting `fb-test` executable should be renamed to `launch` when packaging it as a homebrew application.

The Buildroot environment and compiled binaries are excluded from the Git repository.

### Security Considerations

Homebrew applications currently execute with root privileges. Only execute applications obtained from trusted sources.

Modifications to the root filesystem are performed at your own risk. Always retain a verified NAND backup before making persistent changes.

THE A1200 Homebrew project is an independent community project and is not affiliated with Retro Games Ltd.
