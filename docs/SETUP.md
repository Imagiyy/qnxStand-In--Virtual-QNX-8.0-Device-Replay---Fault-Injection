# Stand-In Target & Host Setup Guide

Detailed setup instructions for **Fedora**, **Ubuntu** (`22.04`/`24.04`), and **Windows** (`10/11 x86_64`), QNX SDP 8.0 VM creation, deployment, and optional runtime `secpol` isolation.

**Pinned environment tested on Fedora (`53/53` target CI) and Ubuntu (`ubuntu-24.04` Host CI):**
- Linux Target Host Tested: Fedora 44 (`x86_64`), QEMU `10.2.2`, QNX SDP 8.0 (`qcc 12.2.0`, `x86_64` & `aarch64le`), `cmake` `4.3`
- Host CI Runner Tested: Ubuntu `24.04 LTS` (`gcc` & `clang` ASan/UBSan, CMake, CTest, CPack, `cppcheck`, `shellcheck`, `ruff`, `mypy`, `clang-tidy`, libFuzzer, `gcovr`)

---

## Terminal Rules

You use two terminals on your host laptop:

| Label | Where you are | Shell |
|---|---|---|
| **[HOST]** (Terminal 1) | Laptop running the QEMU VM serial console | `bash` (Linux) / `cmd.exe` (Windows) |
| **[HOST]** (Terminal 2) | Laptop building, deploying, and SSHing | `bash` (Linux) / `cmd.exe` (Windows) |
| **[QNX]** (inside Terminal 2 after `ssh`) | Shell *inside* the QNX VM (prompt `#`) | `sh`/`ksh` |

- **Linux (`[HOST]`):** Switch every host terminal to `bash` first (`bash` + Enter) before pasting commands (`qnxsdp-env.sh` fails in `zsh`).
- **Windows (`[HOST]`):** Use **Command Prompt (`cmd.exe`)**, not PowerShell (`qnxsdp-env.bat` sets variables in `cmd.exe` only).

---

## Option 1: Linux Host (`x86_64` — Fedora & Ubuntu)

### 1. Prerequisites & Environment

Install host build, QEMU, and networking packages for your distro, plus QNX SDP 8.0 at `~/qnx800`:

**Fedora:**

```sh
sudo dnf install -y git make gcc cmake ninja-build python3 openssh-clients qemu-system-x86 bridge-utils
```

**Ubuntu (`22.04` / `24.04`):**

```sh
sudo apt-get update
sudo apt-get install -y git make gcc cmake ninja-build python3 openssh-client qemu-system-x86 bridge-utils
```

Switch Terminal 1 to `bash` first if your default shell is `zsh`, then verify `qcc`:

```sh
. ~/qnx800/qnxsdp-env.sh
qcc -V 2>&1 | head -n 4
```

### 2. Build & Boot the QNX 8.0 QEMU VM

One-time VM image creation (**Terminal 1**, `bash`, skip if `~/qnx_target/output/ifs.bin` exists):

```sh
mkdir -p ~/.ssh && chmod 700 ~/.ssh
[ -f ~/.ssh/id_ed25519.pub ] || ssh-keygen -q -t ed25519 -N '' -f ~/.ssh/id_ed25519
. ~/qnx800/qnxsdp-env.sh
mkdir -p ~/qnx_target && cd ~/qnx_target
mkqnximage --type=qemu --arch=x86_64 --ssh-ident="$HOME/.ssh/id_ed25519.pub" --build
```

Boot the VM in Terminal 1 (**leave Terminal 1 open**; `Ctrl-A` then `X` shuts down QEMU):

**Method A: Bridged QEMU (`mkqnximage --run`, requires `br0` or `virbr0` + `sudo` / `qemu-bridge-helper`):**

```sh
. ~/qnx800/qnxsdp-env.sh
cd ~/qnx_target
mkqnximage --run
```

Wait for `Startup complete`, press **Enter** once for the `#` prompt, and run:

```sh
ifconfig
```

Note either:
- An IPv4 address on `vtnet0` (`169.254.x.x` or DHCP), **or**
- An IPv6 link-local `fe80::...` address (replace `%vtnet0` with your host bridge name such as `%br0` or `%virbr0`).

**Method B: User-mode loopback QEMU (works cleanly on Ubuntu or Fedora with no `br0`/`virbr0` or `sudo` needed):**

```sh
cd ~/qnx_target
qemu-system-x86_64 -enable-kvm -smp 2 -cpu host -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 -kernel output/ifs.bin \
  -nographic -serial mon:stdio \
  -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 \
  -device virtio-net-pci,netdev=net0
```

*(If `/dev/kvm` is unavailable inside a VM/container, omit `-enable-kvm` and change `-cpu host` to `-cpu max`.)*

### 3. Connect from Terminal 2

In Terminal 2 (`bash`):

**If you used Method A (bridged `mkqnximage --run`):**

```sh
ip link | grep -E 'br0|virbr0'
TARGET_HOST="fe80::5054:ff:fea4:560%br0"   # replace with your <fe80::...>%<bridge>
SCP_HOST="[${TARGET_HOST}]"                # scp requires brackets around IPv6
ssh "root@${TARGET_HOST}" "uname -a"
```

If using IPv4 AutoIP (`169.254.x.x`), add a host route first (`sudo ip route replace 169.254.100.82/32 dev br0`).

**If you used Method B (user-mode loopback):**

```sh
TARGET_HOST="127.0.0.1"
SCP_HOST="127.0.0.1"
ssh -p 2222 "root@${TARGET_HOST}" "uname -a"
```

### 4. Clone, Build, Synthesize & Deploy (Terminal 2, `[HOST]`, `bash`)

```sh
if [ -d standin-qnx ]; then git -C standin-qnx pull --ff-only origin main; else git clone https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git standin-qnx; fi
cd standin-qnx
pwd && ls
. ~/qnx800/qnxsdp-env.sh
make host
make test-host
make qnx            # pass QNX_ARCH=aarch64le for ARM64
make secpol

./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/fault_synth.py --input /tmp/session.jsonl \
  --trace tests/data/sensor_session.bin --out-dir /tmp/synth_faults

# Method A (bridged, port 22): deploy, run quickstart demo & full 53-case CI suite
make deploy QNX_IP="${TARGET_HOST}"
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"
ssh "root@${TARGET_HOST}" "sh /tmp/quickstart.sh"
ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"

# Or Method B (loopback, port 2222): deploy, run quickstart demo & full 53-case CI suite
# make deploy QNX_IP=127.0.0.1 QNX_PORT=2222
# scp -O -P 2222 /tmp/synth_faults/*.yaml root@127.0.0.1:/tmp/synth_faults/
# ssh -p 2222 root@127.0.0.1 "sh /tmp/quickstart.sh"
# ssh -p 2222 root@127.0.0.1 "sh /tmp/run_ci_suite.sh"
```

---

## Option 2: Windows Host (`Windows 10/11 x86_64` — Local Port Forwarding)

### 1. Prerequisites (Terminal 1 or Terminal 2, `cmd.exe`, `[HOST]`)

- `git`, OpenSSH Client, Python 3 (`python`), QEMU for Windows (`winget install -e --id SoftwareFreedomConservancy.QEMU`), and QNX SDP 8.0 at `C:\qnx800`. *(Host ASan/UBSan tests — `make host` and `make test-host` — require Linux or WSL2 Ubuntu.)*

```bat
call C:\qnx800\qnxsdp-env.bat
qcc -V
```

### 2. Build & Boot the VM

One-time image build (`cmd.exe`, Terminal 1):

```bat
if not exist "%USERPROFILE%\.ssh" mkdir "%USERPROFILE%\.ssh"
if not exist "%USERPROFILE%\.ssh\id_ed25519.pub" ssh-keygen -q -t ed25519 -N "" -f "%USERPROFILE%\.ssh\id_ed25519"
call C:\qnx800\qnxsdp-env.bat
if not exist C:\qnx_target mkdir C:\qnx_target
cd /d C:\qnx_target
set "SSH_PUB=%USERPROFILE:\=/%/.ssh/id_ed25519.pub"
mkqnximage --type=qemu --arch=x86_64 --ssh-ident="%SSH_PUB%" --build
```

Launch QEMU directly in **Terminal 1** (`cmd.exe`, `[HOST]` — **leave Terminal 1 open**) with `rng-builtin` and loopback SSH forwarding (`127.0.0.1:2222` -> `22`):

```bat
cd /d C:\qnx_target
"C:\Program Files\qemu\qemu-system-x86_64.exe" -smp 2 -cpu max -m 1G -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 -kernel output/ifs.bin -nographic -serial mon:stdio -object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-pci,netdev=net0
```

Open **Terminal 2** (`cmd.exe`, `[HOST]`), pin the SSH cipher once in `%USERPROFILE%\.ssh\config` (avoids `Corrupted MAC on input` under software emulation), and verify SSH:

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
set QNX_PORT=2222
ssh -p %QNX_PORT% root@127.0.0.1 "uname -a"
```

### 3. Clone, Build, Synthesize & Deploy (Terminal 2, `cmd.exe`, `[HOST]`)

```bat
call C:\qnx800\qnxsdp-env.bat
if not exist standin-qnx (git clone -c core.autocrlf=input "https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git" standin-qnx) else (git -C standin-qnx pull --ff-only origin main)
cd /d standin-qnx
make qnx
make secpol

set QNX_PORT=2222
ssh -n -p %QNX_PORT% root@127.0.0.1 "mkdir -p /tmp/faults /tmp/synth_faults"
scp -O -P %QNX_PORT% build/qnx/standin build/qnx/sensor_real build/qnx/standin_proxy build/qnx/test_client build/qnx/demo_client tests/data/sensor_session.bin tests/run_ci_suite.sh tests/quickstart.sh root@127.0.0.1:/tmp/
scp -O -P %QNX_PORT% faults/*.yaml root@127.0.0.1:/tmp/faults/
ssh -n -p %QNX_PORT% root@127.0.0.1 "chmod +x /tmp/standin /tmp/sensor_real /tmp/standin_proxy /tmp/test_client /tmp/demo_client /tmp/run_ci_suite.sh /tmp/quickstart.sh"
if not exist build\synth_faults mkdir build\synth_faults
ssh -n -p %QNX_PORT% root@127.0.0.1 "/tmp/standin dump --trace /tmp/sensor_session.bin --json" > build\session.jsonl
python -c "open('build/qnx_validator.bat','w',newline='\r\n').write('@echo off\nsetlocal\nset \x22YAML=\x22\n:loop\nif \x22\x25~1\x22==\x22\x22 goto run\nif /i \x22\x25~1\x22==\x22--faults\x22 set \x22YAML=\x25~2\x22\nif /i \x22\x25~x1\x22==\x22.yaml\x22 set \x22YAML=\x25~1\x22\nshift\ngoto loop\n:run\nif \x22\x25YAML\x25\x22==\x22\x22 exit /b 1\nscp -q -O -P 2222 \x22\x25YAML\x25\x22 root@127.0.0.1:/tmp/_val.yaml || exit /b 1\nssh -n -p 2222 root@127.0.0.1 \x22/tmp/standin replay --trace /tmp/sensor_session.bin --mount /dev/sensor0 --faults /tmp/_val.yaml --check-faults\x22\n')"
python tools/fault_synth.py --input build\session.jsonl --trace tests/data/sensor_session.bin --out-dir build\synth_faults --validator build\qnx_validator.bat --validator-mode replay
scp -O -P %QNX_PORT% build/synth_faults/*.yaml root@127.0.0.1:/tmp/synth_faults/

REM Run the 1-command demo or the full target suite:
ssh -n -p %QNX_PORT% root@127.0.0.1 "sh /tmp/quickstart.sh"
ssh -n -p %QNX_PORT% root@127.0.0.1 "sh /tmp/run_ci_suite.sh"
```

---

## Optional: Runtime Security Policy (`secpol`)

Take a cold VM snapshot before pushing a policy (`secpolpush` is runtime-only; rebooting clears it).

**Snapshot (`[HOST]`):**
- Linux: in **Terminal 2**, `cd ~/qnx_target && mkqnximage --stop && cp -a output output_snapshot`, then restart in **Terminal 1** with `mkqnximage --run`.
- Windows: stop QEMU in **Terminal 1** (`Ctrl-A`, `X`), snapshot in **Terminal 2** (`cd /d C:\qnx_target && xcopy /E /I output output_snapshot`), then restart QEMU in **Terminal 1**.

**Push & Verify (Terminal 2: `[HOST]` -> `[QNX]`):**

```sh
# Linux [HOST] — Method A (bridged, port 22):
scp -O build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" "root@${SCP_HOST}:/tmp/"
ssh "root@${TARGET_HOST}"

# Or Linux [HOST] — Method B (loopback, port 2222):
# scp -O -P 2222 build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" root@127.0.0.1:/tmp/
# ssh -p 2222 root@127.0.0.1
```

```bat
REM Or Windows [HOST] (Terminal 2, cmd.exe, loopback port 2222):
set QNX_PORT=2222
scp -O -P %QNX_PORT% build/qnx/standin_secpol.bin "%QNX_TARGET%/x86_64/bin/secpolpush" root@127.0.0.1:/tmp/
ssh -p %QNX_PORT% root@127.0.0.1
```

```sh
# Inside [QNX] (Terminal 2, inside the VM SSH session; requires /tmp/demo_trace.bin from run_ci_suite.sh or /tmp/quickstart_out/demo_trace.bin from quickstart.sh):
[ -f /tmp/demo_trace.bin ] || cp /tmp/quickstart_out/demo_trace.bin /tmp/demo_trace.bin
ln -sPf /tmp/standin_secpol.bin /proc/boot/secpol.bin
/tmp/secpolpush /tmp/standin_secpol.bin
secpol -Q          # prints: policy id:1
on -T standin_t /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" --eof=error --report /tmp/secpol_pass.html --timeout-s 5
```

Verified: `standin_t` can attach `/dev/sensor0` but not `/dev/forbidden0` (`Permission denied`), and a denied client type (`standin_denied_t`) receives `EPERM`. Protection of the backend target path during `standin record` is not verified.

