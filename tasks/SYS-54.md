# SYS-54: Tell a computer over USB which kernel and kexts run, and make the USB network work without setup

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-54` (worktree `~/wt27/SYS-54`) |
| Priority | after INS-06 is merged |
| Value / complexity | 4/5 (the installer's kext manager can then show what a connected phone runs) / 2/5 for step 1, 2/5 for step 2, 4/5 for step 3 |
| Phone use | light (RAM boots; step 3 needs a Windows computer on the cable) |
| Owner needed | no for steps 1 and 2; yes for the Windows check of step 3 |
| Depends on | INS-06 (the installer side, already written and tested against a pretend phone) |
| Related | INS-06, SYS-29 |
| Learnings | `usb`, `kernel`, `tooling` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-54` in `xnu/src`: a new `core/nami_query.c`, small hooks in `qcom/nami_usb.c` |

## Problem

The installer (INS-06) has a kext manager. It can open a boot image from the computer, or read one from the phone in TWRP, but a phone
that runs NamiOS cannot tell it what it runs. `nami.debug` sysctls need SSH, and the kernel's command port (UDP 5141) must not be used for
this: text it does not know goes to the poke script runner, whose lines can write registers.

Two more things stand between a normal computer and that answer. Nothing gives the computer an address on the phone's USB network,
so 192.168.7.1 has to be set by hand. And the phone offers CDC-ECM (`02 06 00`), for which Windows has no driver of its own.

## Goal

Connect a phone that runs NamiOS to a Windows, macOS or Linux computer with nothing set up, open the installer, and see its kexts.

## Steps

1. **Answer the question** in `core/nami_query.c` (it knows nothing about USB; the socket is bound once the interface has its address).
   Listen on UDP **5142**. Same source rule as 5141: only from `ue0` with a source in 192.168.7.0/24 (`IP_RECVIF`, usb L5). The only
   request is one datagram; everything else is dropped without an answer:

   ```
   nami-query 1 kexts <nonce>\n          nonce: 1 to 16 characters of [0-9a-f]
   ```

   The answer goes to the sender's address and port, in datagrams of at most 1400 bytes, split between lines. Each starts with the same line:

   ```
   NAMI/1 kexts <nonce> <part>/<parts>\n
   kernel uuid=1AD479A2-45F0-304E-9F07-A9EBD19F2ABC version=27.3 abi=1 crc=0x199d0550 device=redfin\n
   kext name=QcomSoC version=1.0.0 abi=1 flags=0x0 state=loaded code=0x1234abcd\n
   ```

   - `uuid`: `kern.uuid`. `crc`: `manifest_crc32`, left out when there is no manifest (an all-in-one kernel: no `kext` lines either, and
     `drivers=builtin` in the kernel line). `device`: the codename in `/chosen/nami-board`.
   - `state`: `loaded` or `rejected`. `code`: CRC-32 (zlib's) over the kext's `text_rx`, `data_const_ro` and `data_rw` ranges,
     one after the other, whole (`vmsize`). The manifest's own checksum covers names and addresses only, so two builds of a kext can share it,
     and data kexts (`kexts/data/`) differ in nothing but their tables. Compute it in `nami_kext_early_init()`, before a kext has run: later
     its data has changed. About 2.5 MB in all; leave `code` out for a rejected kext.
   - Values have no spaces. The installer skips lines and keys it does not know, so more can be added later.
   - No serial number, IMEI, address or anything else about the phone or its owner, ever. Read-only: the port never changes anything.
   - At most 10 answers a second.
2. **Give the computer an address:** a small DHCP server on `ue0` only (UDP 67) that offers 192.168.7.1/24 to whoever asks, with a long lease and
   **no router and no DNS option**, or the computer would send its internet traffic to the phone. A computer that sets 192.168.7.1 by hand
   (the maintainer's WSL) must keep working. Behind a switch, `nami.usb.dhcp`, default on.
3. **Windows:** offer CDC-NCM (`02 0d 00`), which Windows 11, macOS and Linux all bring a driver for. It wraps frames in NTBs, so the bulk paths in
   `qcom/nami_usb.c` change. Keep ECM behind `nami.usb.net` until NCM has the same speed and survives usb L1 to L3 (the bulk-IN wedge).

## Done when

- `python3 -c "from installer import phone; print(phone.ask())"` in the INS-06 checkout prints state `ok` with the 17 kexts of the running image:
  verified (driver).
- The installer's Kexts page shows them, and "Open that image" finds the image that was started from memory: a screenshot.
- `kextstat`-style truth: the list matches `nami.debug`'s kext summary on the same boot, also with one kext left out.
- Every other text sent to 5142 gets no answer and does nothing; a request from Wi-Fi gets no answer.
- Step 2: a Linux and a Windows or macOS computer without any setting get 192.168.7.1 and keep their internet connection.
- Step 3: the owner's Windows computer shows the kexts in the installer without a driver download: human-verified.
- `pa27` over USB, the live log (5140) and the command port (5141) still work.

## Stop and report if

- The DHCP server would answer on any interface but `ue0`.
- NCM brings back the bulk-IN wedge: keep ECM and leave step 3 open.

## Result log

