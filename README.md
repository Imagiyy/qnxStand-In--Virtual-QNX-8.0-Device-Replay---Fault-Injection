# Stand-In

**Record a real QNX 8.0 driver, replay it with no hardware, inject faults, and get CI pass/fail.**

Stand-In sits in front of a QNX device driver (a Resource Manager under `/dev/...`),
records every `open / read / write / devctl / close`, and later replays that recording
as a virtual device. You can then inject failures (hang, delay, error, bad data, device
disappearing) and check whether your application survives.

> **License note (QNX Non-Commercial License, Section 4.6(i)):** this project reports
> functional results only. No performance measurements are published. Millisecond values
> in fault files and CLI flags are configured parameters, never measured timings.

**Tested on:**
- **Linux host:** Fedora 44 (`x86_64`), QNX SDP 8.0, QEMU `x86_64` VM (full suite: host tests + QNX target CI `53/53`)
- **Windows host:** Windows 10/11 (`x86_64`), QNX SDP 8.0 (`cmd.exe`), QEMU `x86_64` VM — `make qnx`, `make secpol`, local QEMU VM boot/SSH, trace-aware fault synthesis via QNX target validator, and 50 earlier target CI scenarios functionally verified (newest `--version`/`--junit`/`--crc` target cases verified on Linux; under software-emulated Windows QEMU without KVM, `run_ci_suite.sh`'s system-wide `pidin` check can occasionally flag transient `REPLY` states in background `io-sock`/`dhcpcd` daemons); host ASan/UBSan tests (`make host`, `make test-host`) require Linux or WSL2 (`build-essential`)

---

## How this README works: two terminals, one shell rule

You will use **two separate terminals** on your laptop (**Terminal 1 = VM console, Terminal 2 = everything else**):

| Terminal / Label | Where you are | Shell |
|---|---|---|
| **[HOST]** (Terminal 1) | Your laptop running the QNX QEMU VM | `bash` (Linux) / `cmd.exe` (Windows) |
| **[HOST]** (Terminal 2) | Your laptop for building, deploying, and SSH | `bash` (Linux) / `cmd.exe` (Windows) |
| **[QNX]** (inside Terminal 2 after `ssh`) | Shell *inside* the QNX VM (prompt shows `#`) | `sh`/`ksh` |

- **Linux (`[HOST]`):** Switch to `bash` first on every terminal by typing `bash` and pressing **Enter** on its own line *before* pasting any commands below (`qnxsdp-env.sh` fails in `zsh`).
- **Windows (`[HOST]`):** Use **Command Prompt (`cmd.exe`)**, not PowerShell (`qnxsdp-env.bat` sets session variables in `cmd.exe` only).
- **Do not paste `[QNX]` commands on your laptop**, or `[HOST]` commands inside the QNX VM. The QNX VM has no `make`, `python3`, or `bash` (its prompt shows `#`).

---

## Part 1. What you need

### Linux (`x86_64` — Fedora 44)
- `git`, `make`, `gcc`, `python3`, `openssh-clients` (`ssh`/`scp`/`ssh-keygen`), `qemu-system-x86_64`, and `brctl` (`bridge-utils`)
- **QNX SDP 8.0** installed at `~/qnx800` (free non-commercial licence; register at QNX Everywhere)
- `sudo` rights (QEMU bridge networking setup for `br0` or `virbr0` prompts for `sudo`)

In Terminal 1, enter `bash` first (press Enter so your prompt becomes `bash-...$`), then check the QNX compiler works **[HOST - Linux]**:

```sh
. ~/qnx800/qnxsdp-env.sh
qcc -V 2>&1 | head
```

### Windows 10/11 (`x86_64`)
- `git`, OpenSSH Client (built into Windows 10/11), Python 3 (`python`), and QEMU for Windows (`winget install -e --id SoftwareFreedomConservancy.QEMU`)
- **QNX SDP 8.0** installed at `C:\qnx800`
- *(Optional)* **WSL2 (Ubuntu)** with `build-essential` if you also want to run the Linux host ASan/UBSan unit tests (`make host` and `make test-host`)

In Terminal 1 (`cmd.exe`), load the QNX environment and verify `qcc` **[HOST - Windows]**:

```bat
call C:\qnx800\qnxsdp-env.bat
qcc -V
```

Look for `gcc_ntox86_64` in the output — if it appears, you are ready.

---

## Part 2. Start the QNX virtual machine

<details open>
<summary><strong>Option 1: Linux Host (Fedora 44 — Bridge Networking)</strong></summary>

### 2a. One-time: build the VM image (skip if `~/qnx_target/output/ifs.bin` already exists)

Ensure you have an SSH public key (`~/.ssh/id_ed25519.pub`), then build a QNX 8.0 `x86_64` QEMU image with `sshd` enabled and root key login configured. **[HOST]** (Terminal 1, in `bash`):

```sh
[ -f ~/.ssh/id_ed25519.pub ] || ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519
. ~/qnx800/qnxsdp-env.sh
mkdir -p ~/qnx_target && cd ~/qnx_target
mkqnximage --type=qemu --arch=x86_64 --ssh-ident="$HOME/.ssh/id_ed25519.pub" --build
```

This initializes `~/qnx_target/local/` and builds `~/qnx_target/output/` (`ifs.bin`, `disk-qemu.vmdk`, and `sshd` preconfigured to allow `root` SSH login with your key).

### 2b. Boot the VM

In Terminal 1 (`bash`), start the VM with its interactive serial console. **[HOST]**:

```sh
. ~/qnx800/qnxsdp-env.sh
cd ~/qnx_target
mkqnximage --run
```

- It may prompt for your `sudo` password to configure host bridge networking (`br0`).
- **Leave Terminal 1 open.** It is the VM's serial console (`Ctrl-A` then `x`, or closing the terminal, shuts the VM down).
- Wait until you see `Startup complete` and the QNX login/version banner, then press **Enter** once to get the `#` prompt.

### 2c. Find the VM's address

In Terminal 1 (at the VM's `#` prompt after `Startup complete`), run **[QNX console]**:

```sh
ifconfig
```

Look under `vtnet0` and note one address:
- An IPv4 address on the `inet` line (for example `169.254.100.82`, or a DHCP address if your bridge runs `dnsmasq`), **or**
- An IPv6 link-local address on the `inet6` line starting with `fe80::` (ignore the `%vtnet0` suffix; from your laptop you replace it with your host bridge name such as `%br0`).

> `mkqnximage --getip` often hangs or prints `Failed to find address` when the VM uses IPv4 AutoIP (`169.254.x.x`) instead of DHCP. Reading `ifconfig` on the console always works.

### 2d. Connect from a second terminal

Open a **second** terminal on your laptop, type `bash` and press **Enter** first, then set `TARGET_HOST` and `SCP_HOST` using the address from step 2c and check the host bridge name (`ip link`). **[HOST]** (Terminal 2, in `bash`):

```sh
ip link | grep -E 'br0|virbr0'    # check your host bridge name (usually br0 or virbr0)

# Pick ONE block below and replace with your own address from step 2c:

# Option A: IPv6 link-local address (recommended; works with no extra route):
TARGET_HOST="fe80::5054:ff:fea4:560%br0"   # use your <fe80::...>%<bridge>
SCP_HOST="[${TARGET_HOST}]"                # scp requires brackets around IPv6

# Option B: IPv4 address:
# TARGET_HOST="169.254.100.82"             # replace with your vtnet0 inet address
# SCP_HOST="${TARGET_HOST}"

ssh "root@${TARGET_HOST}" "uname -a"
```

If it prints `QNX noname 8.0.0 ... x86pc x86_64` (accept the host key prompt with `yes` on first connect), SSH is working. If it hangs or fails:
- **IPv4 address unreachable (`169.254.x.x`):** add a direct host route using your bridge from `ip link`:
  ```sh
  sudo ip route replace 169.254.100.82/32 dev br0   # match your IP and bridge
  ssh "root@${TARGET_HOST}" "uname -a"
  ```
- **IPv6 link-local unreachable:** no route is needed — verify the `%<bridge>` suffix matches `ip link` on your laptop (for example `%br0` or `%virbr0`) and do not include `%vtnet0`.
- **Connection refused / timeout:** verify Terminal 1 is still open and finished booting (`Startup complete`).

</details>

<details>
<summary><strong>Option 2: Windows Host (Windows 10/11 — Local Port Forwarding)</strong></summary>

### 2a. One-time: build the VM image (skip if `C:\qnx_target\output\ifs.bin` already exists)

Ensure you have an SSH public key (`%USERPROFILE%\.ssh\id_ed25519.pub`), convert its path to forward slashes (required because `mkqnximage` runs in a POSIX shell and strips Windows backslashes), and build the QNX 8.0 `x86_64` QEMU image. **[HOST]** (Terminal 1, `cmd.exe`):

```bat
if not exist "%USERPROFILE%\.ssh" mkdir "%USERPROFILE%\.ssh"
if not exist "%USERPROFILE%\.ssh\id_ed25519.pub" ssh-keygen -q -t ed25519 -N "" -f "%USERPROFILE%\.ssh\id_ed25519"
call C:\qnx800\qnxsdp-env.bat
if not exist C:\qnx_target mkdir C:\qnx_target
cd /d C:\qnx_target
set "SSH_PUB=%USERPROFILE:\=/%/.ssh/id_ed25519.pub"
mkqnximage --type=qemu --arch=x86_64 --ssh-ident="%SSH_PUB%" --build
```

### 2b. Boot the VM

On Windows, launch QEMU directly instead of `mkqnximage --run` (`mkqnximage --run` disables networking on Windows and passes Linux-only `/dev/urandom` RNG flags). In Terminal 1 (`cmd.exe`), start the VM with `rng-builtin`, `virtio-net-pci`, and loopback-only SSH forwarding (`127.0.0.1:2222` → guest port `22`) **[HOST]**:

```bat
cd /d C:\qnx_target
"C:\Program Files\qemu\qemu-system-x86_64.exe" -smp 2 -cpu max -m 1G -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 -kernel output/ifs.bin -nographic -serial mon:stdio -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-pci,netdev=net0
```

- Binding to `127.0.0.1:2222` keeps the VM local-only (no administrator prompt, bridge, or Windows Firewall rule required).
- Wait until you see `Startup complete`, then press **Enter** once to verify the `#` prompt (`ifconfig` should show `vtnet0` with `inet 10.0.2.15`).
- **Leave Terminal 1 open** until you finish testing. Press `Ctrl+A`, release both keys, then press `X` to shut QEMU down cleanly.

### 2c. Configure SSH cipher and connect from Terminal 2

Under Windows QEMU software emulation with `-cpu max`, QNX OpenSSL AES-GCM negotiation triggers `Corrupted MAC on input`. Pin `aes128-ctr` and `hmac-sha2-256` once in `%USERPROFILE%\.ssh\config` so plain `ssh` and `scp` work without extra flags. Open a **second** `cmd.exe` window **[HOST]** (Terminal 2):

```bat
if not exist "%USERPROFILE%\.ssh" mkdir "%USERPROFILE%\.ssh"
findstr /c:"Host 127.0.0.1" "%USERPROFILE%\.ssh\config" >nul 2>&1
if errorlevel 1 (
echo.
echo Host 127.0.0.1
echo     User root
echo     IdentityFile ~/.ssh/id_ed25519
echo     Ciphers aes128-ctr
echo     MACs hmac-sha2-256
) >> "%USERPROFILE%\.ssh\config"
```

*(Note: this `Host 127.0.0.1` block applies to all ports on `127.0.0.1`. Remove it later if you connect to other local services on `127.0.0.1`.)*

Set `QNX_PORT` and verify SSH:

```bat
set QNX_PORT=2222
ssh -p %QNX_PORT% root@127.0.0.1 "uname -a"
```

Accept the host key prompt (`yes`) on first connect. If it prints `QNX noname 8.0.0 ... x86pc x86_64` with no password prompt, SSH is ready.

</details>

---

## Part 3. Build and deploy

### 3a. Clone and build

**Linux (`[HOST]`, Terminal 2 in `bash`):**

```sh
git clone https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git standin-qnx
cd standin-qnx
pwd && ls
. ~/qnx800/qnxsdp-env.sh
make host          # builds host-portable core/ objects + build/host/standin_host
make test-host     # Section 4.6(i) token check + ASan/UBSan C tests + Python tests
make qnx           # cross-compiles build/qnx/{standin,sensor_real,standin_proxy,test_client,demo_client} (QNX_ARCH=x86_64|aarch64le)
make secpol        # compiles optional secpol/standin.pol -> build/qnx/standin_secpol.bin
```

Host and QNX builds also support CMake (`cmake -B build/cmake -G Ninja && cmake --build build/cmake && ctest --test-dir build/cmake --output-on-failure` on host, or `-DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake [-DQNX_ARCH=aarch64le]` for QNX), CPack archives (`cpack --config build/cmake/CPackConfig.cmake`), downstream `find_package(standin)` / `pkg-config` (`standin.pc`), and staged installation of binaries, `libstandin_core.a`, C++17-compatible headers, fault YAMLs, `man/man1/*.1`, and bash/zsh completions (`cmake --install` or `make install DESTDIR=/tmp/stage PREFIX=/usr`).

Copy the URL as plain text. If your paste shows `[ ]` or `( )`, delete them and keep only the `https://` address. Run `pwd` and `ls` to confirm you are in `standin-qnx` before running `make`.

**Windows (`[HOST]`, Terminal 2 in `cmd.exe`):**

```bat
call C:\qnx800\qnxsdp-env.bat
if not exist standin-qnx git clone -c core.autocrlf=input "https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git" standin-qnx
cd /d standin-qnx
cd && dir
make qnx
make secpol
```

*(If pasting the clone command shows `[ ]` or `( )`, delete them and keep only the plain `https://` URL; run `cd` and `dir` to confirm you are in `standin-qnx` before running `make`.)*

This cross-compiles `build/qnx/{standin,sensor_real,standin_proxy,test_client,demo_client}` and compiles the optional `build/qnx/standin_secpol.bin`. *(Host ASan/UBSan tests — `make host` and `make test-host` — require Linux or a WSL2 Ubuntu shell with `build-essential`.)*

### 3b. Generate extra fault files and copy everything to the VM

**Linux (`[HOST]`, Terminal 2 in `bash`):**

```sh
./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/ai_fault_gen.py --input /tmp/session.jsonl \
  --trace tests/data/sensor_session.bin --out-dir /tmp/synth_faults

make deploy QNX_IP="${TARGET_HOST}"
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"
```

**Windows (`[HOST]`, Terminal 2 in `cmd.exe` — no WSL required):**

Deploy binaries, base faults, and the CI script first (`-n` prevents `ssh` from consuming pasted lines in `cmd.exe`), then dump `sensor_session.bin` using `/tmp/standin` on the QNX VM, validate and synthesize `synth_faults/*.yaml` via a thin QNX validator wrapper, and upload them:

```bat
set QNX_PORT=2222
ssh -n -p %QNX_PORT% root@127.0.0.1 "mkdir -p /tmp/faults /tmp/synth_faults"
scp -O -P %QNX_PORT% build/qnx/standin build/qnx/sensor_real build/qnx/standin_proxy build/qnx/test_client build/qnx/demo_client tests/data/sensor_session.bin tests/run_ci_suite.sh root@127.0.0.1:/tmp/
scp -O -P %QNX_PORT% faults/*.yaml root@127.0.0.1:/tmp/faults/
ssh -n -p %QNX_PORT% root@127.0.0.1 "chmod +x /tmp/standin /tmp/sensor_real /tmp/standin_proxy /tmp/test_client /tmp/demo_client /tmp/run_ci_suite.sh"
if not exist build\synth_faults mkdir build\synth_faults
ssh -n -p %QNX_PORT% root@127.0.0.1 "/tmp/standin dump --trace /tmp/sensor_session.bin --json" > build\session.jsonl
python -c "open('build/qnx_validator.bat','w',newline='\r\n').write('@echo off\nsetlocal\nset \x22YAML=\x22\n:loop\nif \x22\x25~1\x22==\x22\x22 goto run\nif /i \x22\x25~1\x22==\x22--faults\x22 set \x22YAML=\x25~2\x22\nif /i \x22\x25~x1\x22==\x22.yaml\x22 set \x22YAML=\x25~1\x22\nshift\ngoto loop\n:run\nif \x22\x25YAML\x25\x22==\x22\x22 exit /b 1\nscp -q -O -P 2222 \x22\x25YAML\x25\x22 root@127.0.0.1:/tmp/_val.yaml || exit /b 1\nssh -n -p 2222 root@127.0.0.1 \x22/tmp/standin replay --trace /tmp/sensor_session.bin --mount /dev/sensor0 --faults /tmp/_val.yaml --check-faults\x22\n')"
python tools/ai_fault_gen.py --input build\session.jsonl --trace tests/data/sensor_session.bin --out-dir build\synth_faults --validator build\qnx_validator.bat --validator-mode replay
scp -O -P %QNX_PORT% build/synth_faults/*.yaml root@127.0.0.1:/tmp/synth_faults/
```

### 3c. Open a shell inside the VM

- **Linux (`[HOST]`):** `ssh "root@${TARGET_HOST}"`
- **Windows (`[HOST]`):** `ssh -p %QNX_PORT% root@127.0.0.1`

Your prompt changes to `#`. **Everything marked `[QNX]` in Part 4 is typed inside this SSH session.**

---

## Part 4. Try it (about ten minutes)

### Step 1. Run the fake sensor driver and a client directly

**[QNX]**

```sh
slay -f standin; slay -f sensor_real; slay -f demo_client
/tmp/sensor_real &
sleep 1
/tmp/demo_client --naive /dev/sensor_real
```

You should see six sensor samples (`seq=0` through `seq=5`) and `status=PASS`. `sensor_real` is a simulated sensor driver that comes with this project.

### Step 2. Record it

**[QNX]**

```sh
/tmp/standin record --target /dev/sensor_real --mount /dev/sensor_rec --out /tmp/demo_trace.bin &
sleep 1
/tmp/demo_client --naive /dev/sensor_rec > /tmp/rec_client.out
slay standin; sleep 1; slay -f standin
/tmp/standin dump --trace /tmp/demo_trace.bin
```

`standin record` stands in front of the driver at `/dev/sensor_rec`, forwards every call to
`/dev/sensor_real`, and saves them to `/tmp/demo_trace.bin`. `dump` prints the recorded
requests (`OPEN`, six `READ`s, `CLOSE`). *(Always send plain `slay standin` before `slay -f standin` so `standin record` flushes the final trace header.)*

### Step 3. Kill the driver and replay with no hardware

**[QNX]**

```sh
slay -f sensor_real
ls /dev/sensor_real            # should say: No such file or directory
/tmp/standin replay --trace /tmp/demo_trace.bin --mount /dev/sensor0 --eof=error -v > /tmp/replay.log 2>&1 &
sleep 1
/tmp/demo_client --naive /dev/sensor0 > /tmp/replay_client.out
slay standin; sleep 1; slay -f standin
grep '^demo_client\[' /tmp/rec_client.out > /tmp/rec_samples.txt
grep '^demo_client\[' /tmp/replay_client.out > /tmp/replay_samples.txt
diff /tmp/rec_samples.txt /tmp/replay_samples.txt && echo IDENTICAL
```

`IDENTICAL` means the client got the exact same data from the replay as from the real driver,
with the driver gone.

### Step 4. Inject a hang and watch a bad client fail

`faults/hang_read3.yaml` makes the third read never answer. `standin test` runs your
client against the replay and reports PASS or FAIL.

**[QNX]** A client that waits forever fails (exit code `1` — when the watchdog fires, `standin test` stops `standin replay` first so the parked read drains with `ENODEV`, the naive client prints `errno=19` and exits `1`, and the FAIL banner reads `watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0` with `drained=1`, `unblocks=0`):

```sh
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --naive /dev/sensor0" \
  --eof=error --report /tmp/fail.html --json /tmp/fail.json --timeout-s 2
echo "exit code: $?"
```

**[QNX]** A client with a timeout and retry unblocks with `EINTR` (`unblocks=1`) and passes (exit code `0`):

```sh
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" \
  --eof=error --report /tmp/pass.html --json /tmp/pass.json --timeout-s 5
echo "exit code: $?"
```

Exit codes: **0** = PASS, **1** = FAIL (reason shown on the report banner),
**2** = harness error (bad arguments, bad YAML, and so on; no report is written).

### Step 5. Look at the HTML reports

**Type `exit` first to leave the VM SSH session and return to Terminal 2's `[HOST]` prompt before running `scp` or opening the HTML files**, then copy the reports to your laptop and open them:

**Linux (`[HOST]`, `bash`):**
```sh
scp -O "root@${SCP_HOST}:/tmp/pass.html" "root@${SCP_HOST}:/tmp/fail.html" /tmp/
xdg-open /tmp/pass.html
xdg-open /tmp/fail.html
```

**Windows (`[HOST]`, `cmd.exe`):**
```bat
scp -O -P %QNX_PORT% root@127.0.0.1:/tmp/pass.html root@127.0.0.1:/tmp/fail.html "%TEMP%"
start "" "%TEMP%\pass.html"
start "" "%TEMP%\fail.html"
```

You get a PASS/FAIL banner, a timeline of requests, and fault badges. *(Copying to `/tmp/` or `%TEMP%` keeps your `standin-qnx` git tree clean.)*

---

## Key Differentiators

### 1. Pure-C Output Contracts (`--expect-substr`, `--forbid-substr`, `--expect-golden`)
A naive client that accepts corrupted or stale bytes and exits `0` must not pass CI. `standin test` captures client stdout to a bounded temp file (`1 MiB` max; overflow fails rather than truncating) and enforces up to 8 `--expect-substr` / `--forbid-substr` rules or byte-for-byte `--expect-golden` (with optional `--golden-prefix`) checks, reporting `CONTRACT_VIOLATION: <rule>` in HTML/JSON reports:

```sh
# Naive client exits 0 on bit-flipped/zeroed/stale data -> caught and FAILED:
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/corrupt_flip.yaml \
  --cmd "/tmp/demo_client --naive /dev/sensor0" \
  --forbid-substr "ch0=-" --eof=error --report /tmp/flip_naive.html

# Guarded client rejects bad sample (safety=REJECT_CORRUPT) -> PASS:
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/corrupt_flip.yaml \
  --cmd "/tmp/demo_client --guard-validate /dev/sensor0" \
  --expect-substr "safety=REJECT_CORRUPT" --forbid-substr "ch0=-" \
  --eof=error --report /tmp/flip_guarded.html
```

Independent, combinable client guards in `qnx/demo_client.c`:
`--guard-timeout` (`_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY`), `--guard-retry` (`EAGAIN`, `EIO`, `EINTR`, `ETIMEDOUT`), `--guard-validate` (byte count, advancing `seq`, `[0..5000]` mV bounds), and `--guard-reconnect` (`ENODEV`, `EBADF`, `ENOENT`).

### 2. Uncooperative `_NTO_CHF_UNBLOCK` Deadlock Testing (`ignore_unblock` + `--isolated`)
On QNX Neutrino, a thread `REPLY`-blocked on a server that ignores `_PULSE_CODE_UNBLOCK` keeps the entire process wedged even after `exit(0)` or `SIGKILL` (verified on QNX 8.0 target).
- `ignore_unblock: true` on `hang` rules ([faults/hang_uncoop_read3.yaml](faults/hang_uncoop_read3.yaml)) leaves the request parked, records `"unblock ignored"` in the HTML/JSON timeline, and keeps serving other clients.
- `standin test` latches `TIMEOUT`, stops `standin replay` **first** to drain parked `rcvid`s with `MsgError(rcvid, ENODEV)`, and only then reaps the client.
- `demo_client --isolated` runs blocking I/O in a detached worker process (stdout/stdin redirected to `/dev/null`), prints `safety=SAFE_STATE`, and exits `0` on a bounded deadline:

```sh
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_uncoop_read3.yaml \
  --cmd "/tmp/demo_client --isolated /dev/sensor0" \
  --expect-substr "safety=SAFE_STATE" --eof=error --report /tmp/uncoop_iso.html
```

### 3. Live `devc-ser8250` Stock Serial Fault Injection (`--serial`)
Records live `OPEN`, `DEVCTL` (`tcgetattr`/`tcsetattr`/`stty`), `WRITE`, and `CLOSE` against a spare `devc-ser8250` port (no `read()` is exercised on serial; QEMU's 16550A does not loop TX back to RX), removes the real driver, and runs `DEVCTL` `errno` ([serial_devctl_errno.yaml](faults/serial_devctl_errno.yaml)), `WRITE` cooperative `hang` ([serial_write_hang.yaml](faults/serial_write_hang.yaml)), and `WRITE` `vanish` ([serial_vanish.yaml](faults/serial_vanish.yaml)) against `--serial --naive` (FAIL) vs. `--serial --robust` (PASS, explicit `at-least-once` write retry policy).

---

## Part 5. Run the full automated test suite

Make sure Part 3b (deploying binaries and `/tmp/synth_faults/*.yaml`) was run, then execute the target CI suite from Terminal 2:

- **Linux (`[HOST]`):** `ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"`
- **Windows (`[HOST]`):** `ssh -n -p %QNX_PORT% root@127.0.0.1 "sh /tmp/run_ci_suite.sh"`

It runs every scenario (hang, delay, errno, corrupt, vanish, bad YAML, stock `devc-ser8250` serial driver record/replay, `--version`, `--junit` XML, `--crc` v2 record/replay parity, plus `--check-faults` on every YAML file) and checks `pidin` after every case so no leftover process, stale mount, or unexpected `REPLY`-blocked thread remains.
Expected final summary line:

```text
=== CI SUMMARY: passed=53 failed=0 reports=/tmp/ci_reports ===
```

*(Note for Windows QEMU without KVM: because `run_ci_suite.sh` snapshots system-wide `pidin` states over SSH under software emulation, background QNX daemons such as `system/bin/io-sock` or `system/bin/dhcpcd` may occasionally be caught mid-IPC in `REPLY` state and trigger a false-positive `unclean pidin` line even when all 53 Stand-In functional cases pass with zero leaked `standin`/`demo_client`/`sensor_real` processes.)*

Some scenarios are *expected to make the client fail* (for example an injected `EIO`).
The suite asserts the expected outcome for each scenario.

---

## Part 6. Optional: runtime security policy (`secpol`)

> **Take a VM snapshot first** and keep a second SSH session open. A wrong policy can lock
> you out of SSH. Rebooting the VM clears the runtime policy (it is never baked into the image).

Take a cold snapshot in Terminal 2 (**[HOST]**, stopping the VM cleanly first — remember to re-check your VM address/port after rebooting):

**Linux (`[HOST]`, `bash`):**
```sh
(
  . ~/qnx800/qnxsdp-env.sh
  cd ~/qnx_target
  mkqnximage --stop
  cp -a output "output_snapshot_$(date +%Y%m%d_%H%M)"
)
```

**Windows (`[HOST]`, `cmd.exe`):**
First stop QEMU in Terminal 1 (`Ctrl+A`, then `X`), then copy the image directory in Terminal 2:

```bat
cd /d C:\qnx_target
xcopy /E /I output output_snapshot
```

Restart the VM in Terminal 1 (`mkqnximage --run` on Linux, or the QEMU command from Step 2b on Windows), re-check your address/port in Terminal 2, then push `standin_secpol.bin` and `secpolpush`:

- **Linux (`[HOST]`):**
  ```sh
  scp -O build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" "root@${SCP_HOST}:/tmp/"
  ssh "root@${TARGET_HOST}"
  ```
- **Windows (`[HOST]`):**
  ```bat
  scp -O -P %QNX_PORT% build/qnx/standin_secpol.bin "%QNX_TARGET%/x86_64/bin/secpolpush" root@127.0.0.1:/tmp/
  ssh -p %QNX_PORT% root@127.0.0.1
  ```

Activate the policy and run a confined `standin test` inside the VM (**[QNX]**):

```sh
ln -sPf /tmp/standin_secpol.bin /proc/boot/secpol.bin
/tmp/secpolpush /tmp/standin_secpol.bin
secpol -Q          # prints: policy id:1
on -T standin_t /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" --eof=error --report /tmp/secpol_pass.html --timeout-s 5
```

Verified: `standin_t` may attach `/dev/sensor0` but not `/dev/forbidden0`
(`Permission denied`); a client in `standin_denied_t` gets `EPERM`. Only processes started
with `on -T <type>` are confined; everything else stays permissive. Protection of the
backend driver path during `standin record` was **not** verified.

---

## Troubleshooting

| Symptom | Fix |
|---|---|
| `This script can be sourced only from bash` (Linux) | Type `bash` + Enter first on your `[HOST]` terminal, then `cd` into `standin-qnx` and source `qnxsdp-env.sh` |
| `bash: syntax error near unexpected token '('` or `protocol '[https' is not supported` after `git clone` | The URL was pasted as a markdown link; retype it as plain text (only the `https://` address, no `[ ]` or `( )`) |
| `qcc` or `mkqnximage` not recognized on Windows | Use `cmd.exe` (not PowerShell) and run `call C:\qnx800\qnxsdp-env.bat` in that window first |
| `--ssh-ident refers to non-existent file: C:Users...` (Windows) | Pass forward slashes in `--ssh-ident` (`set "SSH_PUB=%USERPROFILE:\=/%/.ssh/id_ed25519.pub"`), as shown in Step 2a |
| `Parameter 'qom-type' does not accept value 'rng-random'` or `Networking not supported` (Windows) | Do not use `mkqnximage --run` on Windows; launch `qemu-system-x86_64.exe` directly with `-object rng-builtin` and `-netdev user` (Step 2b) |
| QEMU hangs at `Booting from ROM..` (Windows) | Use `-cpu max` instead of `-cpu qemu64` (Step 2b) |
| `Corrupted MAC on input` on Windows `ssh`/`scp` | Add the `Host 127.0.0.1` block (`Ciphers aes128-ctr`, `MACs hmac-sha2-256`) to `%USERPROFILE%\.ssh\config` (Step 2c) — make sure Notepad did not save it as `config.txt` |
| Pasted `scp` or `python` lines skipped after `ssh` in `cmd.exe` (Windows) | Pass `-n` to every non-interactive `ssh` command (`ssh -n -p %QNX_PORT% ...`) so `ssh` does not consume pasted lines from stdin |
| `OSError: [WinError 193]` when running `ai_fault_gen.py` on Windows | Pass `--validator build\qnx_validator.bat --validator-mode replay` as shown in Step 3b so `ai_fault_gen.py` validates through QNX `/tmp/standin` instead of trying to run an ELF binary on Windows |
| `REPLY-blocked process detected in pidin` showing `io-sock` or `dhcpcd` on Windows QEMU | Transient QNX networking IPC caught mid-call under software-emulated QEMU (not a leaked Stand-In process — verify no `standin`, `demo_client`, `test_client`, or `sensor_real` process is listed) |
| `python3` opens Microsoft Store on Windows | Use `python` instead of `python3` in `cmd.exe` |
| `slay: command not found` or `/tmp/sensor_real: No such file` | You typed a `[QNX]` command on your laptop; `ssh` into the VM first |
| `Usage: make deploy QNX_IP=<target-ip>` (Linux) | `TARGET_HOST` is empty in your current shell; re-run step 2d |
| `ssh` hangs or `No route to host` (Linux) | Re-check `ifconfig` (2c) and `ip link` bridge name (2d); for IPv4 AutoIP run `sudo ip route replace <ip>/32 dev <bridge>` |
| `Connection refused` on Windows `ssh -p 2222` | Verify Terminal 1 finished booting (`Startup complete`) and `ifconfig` at the `#` prompt shows `vtnet0` with `inet 10.0.2.15` |
| `Permission denied (publickey)` on `ssh root@...` | Rebuild the VM image with `--ssh-ident` pointing to your `id_ed25519.pub` (step 2a) |
| `REMOTE HOST IDENTIFICATION HAS CHANGED!` | Clear the old entry after rebuilding a VM: `ssh-keygen -R "<address>"` (or `ssh-keygen -R "[127.0.0.1]:2222"` on Windows) |
| `/dev/sensor0: No such file or directory` | `standin replay` / `record` is not running; check `pidin \| grep standin` |
| Stale processes confuse results | `slay -f standin; slay -f sensor_real; slay -f demo_client` inside `[QNX]` |
| Suite fails on `synth_*` or count is not 53 | Run the `ai_fault_gen.py` + `scp` of `synth_faults/*.yaml` in step 3b |
| Security policy locked you out | Reboot the VM (the runtime policy is cleared on reboot) |

---

## Reference

### Commands

| Command | Purpose |
|---|---|
| `standin record --target T --mount M --out trace.bin [--crc] [--mode 0660] [--uid id] [--gid id]` | Proxy and record (`--crc` enables v2 CRC32C) |
| `standin replay --trace trace.bin --mount M [--faults f.yaml]` | Virtual device, with optional faults (`--mode`, `--uid`, `--gid`) |
| `standin test --trace T --faults F --cmd "<client>" --report out.html [--json out.json] [--junit out.xml] [--timeout-s N]` | Run a client and judge it (HTML/JSON/JUnit XML) |
| `standin dump --trace trace.bin [--json]` | Print a trace (v1 or CRC-verified v2) |
| `standin --version` / `standin_host --version` | Print version (`-V`) |

All subcommands and `standin_proxy` use `getopt_long()`, default device permissions to `0660`, and drop unneeded root abilities via `procmgr_ability()` after `resmgr_attach()`. Replay flags: `--eof=wrap|zero|error`, `--match=relaxed|strict`, `--extra-opens=reuse|enodev`,
`--on-mismatch=default|enosys|einval`, `--mode=<octal>` (default `0660`), `--uid=<id>`, `--gid=<id>`, `--check-faults`, `-v`, `-V` (`--timing` is accepted for compatibility and deprecated). See `man/standin.1`, `man/standin_host.1`, and `completions/`.

### Fault types (YAML)

`delay`, `hang`, `errno`, `corrupt` (flip/zero/overwrite/stale/truncate), `vanish`
(optionally `recover_after_ms`). See `faults/` for ready-made files.

### Verified targets

- **`sensor_real`** (simulated sensor): proxy parity, record, replay, `standin test` (including output contracts and `--isolated` process isolation), all five fault types on `READ` (including `ignore_unblock: true` on `hang`), and `DEVCTL` `errno`.
- **`devc-ser8250`** (stock QNX serial driver, spare unit on `/dev/ser2` or `/dev/ser3`):
  - Verified operations: `OPEN`, `DEVCTL` (`tcgetattr`/`tcsetattr`/`stty`), `WRITE`, and `CLOSE` — live record, replay with the real driver removed, and fault injection (`DEVCTL` `errno`, `WRITE` cooperative `hang`, and `WRITE` `vanish` + `recover_after_ms`) with `--serial --naive` failing and `--serial --robust` (at-least-once write retry policy) passing.
  - `READ` on `devc-ser8250` is **not** claimed: `DCMD_CHR_SERCTL` (`_SERCTL_LOOP_CHG | _SERCTL_LOOP`) returns `0` from the driver, but QEMU's 16550A emulation does not loop transmitted bytes back to RX (`read()` timed out with `EINTR`).

### QNX API map

| QNX API | File | Functions |
|---|---|---|
| `resmgr_attach` / `resmgr_detach` | `qnx/replay.c`, `qnx/record.c`, `qnx/sensor_real.c`, `qnx/standin_proxy.c` | `standin_replay_main()`, `replay_trigger_vanish()`, `replay_vanish_recover_pulse()`, `standin_record_main()` |
| `iofunc_*` defaults and verify calls | `qnx/replay.c`, `qnx/record.c` | `replay_io_open/close_ocb/read/write/devctl()`, `record_io_*()` |
| `MsgReply` / `MsgReplyv` / `MsgError` | `qnx/pending.c` | `pending_handle_pulse()`, `pending_handle_unblock()` (`EINTR`), `pending_drain_shutdown()` (`ENODEV`) |
| `SIGEV_PULSE` timers | `qnx/pending.c`, `qnx/replay.c` | `pending_arm_delay_iov()`, `pending_handle_pulse()` |
| `pulse_attach`, `message_connect` | `qnx/replay.c` | `standin_replay_main()` |
| `io_unblock` | `qnx/replay.c`, `qnx/pending.c` | `replay_io_unblock()` -> `pending_handle_unblock()` |
| `TimerTimeout` | `qnx/demo_client.c`, `qnx/test_client.c`, `qnx/record.c` | `run_robust()`, `timed_read()`, `arm_backend_timeout()` |
| `secpol` | `secpol/standin.pol` | built by `make secpol`, applied with `secpolpush` and `on -T` |
| `procmgr_ability` | `qnx/qnx_priv.h`, `qnx/replay.c`, `qnx/record.c`, `qnx/standin_proxy.c` | `standin_drop_rm_abilities()` |
| `slog2` (`slog2_register` / `vslog2f`) | `qnx/qnx_log.h`, `qnx/replay.c`, `qnx/record.c`, `qnx/test.c` | `qnx_log_init()`, `qnx_log_msg()` |

Design rule: I/O handlers never block. `delay` and `hang` park the request and return
`_RESMGR_NOREPLY`; the reply comes later from a timer pulse or from `io_unblock`.

### Scope and limitations

**Out of scope:** `mmap`, `select`/`ionotify`, block drivers, `io-sock`, `devctl()` structs with embedded pointers.

**Known limitations**

- Faults on `OPEN`: only `errno` is applied (no target test). `delay`, `hang`, `corrupt`, `vanish` are not applied on `OPEN`.
- `DEVCTL`: `errno` is target-verified (on `sensor_real` and `devc-ser8250`); `hang`, `vanish`, `corrupt`, `delay` are implemented but not target-verified on `DEVCTL`.
- `WRITE`: `errno`, `hang` (including `ignore_unblock` support), `vanish`, and `delay` are implemented; `hang` and `vanish` are target-verified on `devc-ser8250` (`errno` and `delay` on `WRITE` are not target-verified). `corrupt` is not implemented on `WRITE`.
- `READ`: all five fault classes (plus `ignore_unblock: true` on `hang`) are target-verified on `sensor_real`; `READ` is not claimed on `devc-ser8250` under QEMU.
- No interrupt simulation; replay works at the Resource Manager message layer.
- Transfers are capped at 64 KiB; non-default `xtype` reads/writes return `ENOSYS`.
- `standin replay` is single-threaded; `standin record` uses a thread pool.
- Replay follows the recorded per-session call order; it does not generalize across reordered calls.
- Requests rejected by `iofunc_read_verify` / `iofunc_write_verify` are not recorded.
- `--eof=error` returns `ENODATA` after the recorded reads run out.
- `corrupt` detection depends on the client; `--naive` clients check return codes and sizes only, while `demo_client --guard-validate` checks byte count, advancing `seq`, and `[0..5000]` mV payload bounds.
- `tools/ai_fault_gen.py` default mode is deterministic **trace-aware fault synthesis**, not AI. The `--llm` path was not exercised.
- Some suite scenarios deliberately expect the client to fail; the suite asserts the expected outcome per scenario.

**Observed errnos on QNX 8.0 (QEMU):** `EINTR` (4) after `TimerTimeout` on a hung read; `ENODEV` (19) for the request that triggers `vanish`; `EBADF` (9) on already-open fds after `vanish`; `ENOENT` (2) on a fresh `open()` while vanished.

### Prior art

- **`umockdev` (Linux):** record/replay of `ioctl`/`sysfs` using `LD_PRELOAD`; Linux-only, not QNX message passing.
- **`QSplintNX`:** interposes on live QNX drivers to filter malicious calls; Stand-In records benign behaviour and replaces the device.
- **Commercial vECU/SIL tools:** target AUTOSAR stacks, not generic POSIX/QNX Resource Managers.
- **QEMU / Renode:** need hand-written hardware models; Stand-In works from recorded traffic.

### License

MIT. See [LICENSE](LICENSE).
