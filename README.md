
# A1200

Unleash the potential of THE A1200 with full root access, native Linux tools, and homebrew applications.

This project explores the Linux environment underlying THE A1200 and provides technical documentation, tools for system exploration and recovery, and a foundation for running native Linux applications alongside the original Amiga experience.

## Before you begin

These instructions are intended for your own hardware. Accessing the internal UART requires opening the machine, and changing system files on the internal NAND carries a risk of rendering it unbootable. Keep a recovery backup before modifying persistent storage.

## 1. UART serial console

### Requirements

- THE A1200
- Flipper Zero configured in USB-UART bridge mode
- Three jumper wires
- A Linux host with Python 3 and picocom

On Debian, Ubuntu or Linux Mint, install picocom:

```bash
sudo apt install picocom
```

### Locating the UART

Three exposed solder pads near the inside corner of the motherboard are marked RX, TX and GND, from left to right as viewed in the photograph below.

![Location of the A1200 UART pads](<images/A1200 motherboard UART pad callouts.png>)

### Connecting the Flipper Zero

With THE A1200 powered off, connect the UART pads as follows:

| THE A1200 | Flipper Zero |
| --- | --- |
| RX | Pin 13 (TX) |
| TX | Pin 14 (RX) |
| GND | Pin 11 (GND) |

![UART connections between THE A1200 and Flipper Zero](images/uart-flipper-pinout.png)

Only RX, TX and GND are required. Do not connect a power supply pin. Verify the UART logic levels and adapter compatibility before using alternative hardware.

Connect the Flipper Zero to the Linux host over USB and configure it in USB-UART bridge mode.

### Serial console

The UART baud rate is 115200.

From the root of the repository, open the serial terminal:

```bash
./tools/picocom.sh
```

The script runs:

```bash
sudo picocom -b 115200 /dev/ttyACM0
```

The serial device may differ on your host. Adjust the device path if necessary.

## 2. Interrupting U-Boot

Close picocom and any other application using the UART before running the interruption script.

With THE A1200 powered off, execute:

```bash
sudo python3 ./tools/interrupt-boot.py
```

Power on THE A1200 while the script is running.

After the script successfully interrupts the U-Boot boot sequence, it exits and returns control to the host terminal.

Open an interactive serial session:

```bash
./tools/picocom.sh
```

Press Enter if necessary to display the U-Boot prompt.

## 3. Obtaining initial root access

At the U-Boot prompt, temporarily override the Linux boot arguments:

```text
setenv bootargs console=ttyS0,115200 root=/dev/none init=/init loglevel=7 partitions=boot@nanda:rootfs@nandb:UDISK@nandc mem=512M CONSOLE_DEVICE=ttyS0
```

Continue the boot sequence:

```text
run boot_normal
```

Allow Linux to start. The root shell should become available through the serial console without requiring the original root password.

Verify the current identity:

```sh
id
```

The output should contain `uid=0(root)`.

**Do not run `saveenv`.** These U-Boot changes are intended to be temporary. This procedure does not change the root password.

## 4. Establishing persistent root access

To establish password-protected root access after a normal boot, update the root account's password hash in `/etc/shadow`.

### Generate a password hash on the Linux host

In a separate host terminal, run:

```bash
openssl passwd -5
```

Enter the desired root password when prompted. This generates a SHA-256 crypt password hash in the following format:

```text
$5$SALT$HASH
```

Retain the complete generated value, including all dollar signs. Never publish the password, its hash, or a copy of the shadow file.

### Back up the shadow file

Before editing the file, make a protected backup on writable storage. For a temporary backup on the device, if /tmp is writable:

```sh
umask 077
cp /etc/shadow /tmp/shadow.a1200-backup
chmod 600 /tmp/shadow.a1200-backup
```

A backup in /tmp may be lost when the device restarts. Retain a separate private recovery copy before rebooting if needed. Do not proceed without a valid backup.

### Remount the internal NAND read-write

From the A1200 root shell:

```sh
mount -o remount,rw /
```

### Update the root password

Open the shadow file using vi:

```sh
vi /etc/shadow
```

Locate the line beginning with `root:`. The second colon-separated field is the password hash. Replace only that field with the complete hash generated on the Linux host.

For illustration only:

```text
root:OLD_HASH:REMAINING_FIELDS
root:$5$SALT$HASH:REMAINING_FIELDS
```

Preserve all actual remaining fields, colons, and other account entries. Do not literally enter the placeholder text above, and do not leave the password field empty.

Save and exit vi using `:wq`.

### Restore the read-only filesystem

Synchronize the changes and return the root filesystem to read-only:

```sh
sync
mount -o remount,ro /
mount | grep /dev/nandb
```

Verify that the root filesystem and associated mounts backed by /dev/nandb report `ro` before proceeding.

Restart normally without applying the temporary U-Boot override, and verify that the new root password works at the serial login prompt. Keep your recovery access available until successful login has been confirmed.

## 5. Development status

The project has established a working Buildroot cross-compilation environment for native ARM hard-float (armhf) binaries. Bash, Coreutils and Sudo are being prepared alongside the existing system exploration and recovery tools.

## Native Homebrew Launcher

hblauncher allows THE A1200 to run native Linux homebrew
applications while retaining access to the original Amiga carousel.

- [Homebrew Launcher Documentation](homebrew/README.md)
- [Download Precompiled Binaries](../../releases)

## License

Original project source code is licensed under the GNU General Public License version 3.0 only (GPL-3.0-only). See [LICENSE](LICENSE).

Third-party software retains its respective upstream licenses and copyright notices. Official releases of the original project are intended to be available without charge. [Buy Me A Coffee on Ko-Fi.](https://ko-fi.com/kougyoku)
