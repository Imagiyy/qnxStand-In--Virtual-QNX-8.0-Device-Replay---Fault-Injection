# Troubleshooting

| Symptom | Fix |
|---|---|
| `bash: syntax error near unexpected token '('` or `protocol '[https' is not supported` after `git clone` | URL was pasted as a Markdown link; keep only the plain `https://...` address (no `[ ]` or `( )`) |
| `This script can be sourced only from bash` (Linux) | Type `bash` + Enter first on your `[HOST]` terminal before sourcing `qnxsdp-env.sh` |
| `qcc` or `mkqnximage` not recognized on Windows | Use `cmd.exe` (not PowerShell) and run `call C:\qnx800\qnxsdp-env.bat` first |
| `--ssh-ident refers to non-existent file: C:Users...` (Windows) | Pass forward slashes in `--ssh-ident` (`set "SSH_PUB=%USERPROFILE:\=/%/.ssh/id_ed25519.pub"`) per [docs/SETUP.md](SETUP.md) |
| `Parameter 'qom-type' does not accept value 'rng-random'` or `Networking not supported` (Windows) | Do not use `mkqnximage --run` on Windows; launch `qemu-system-x86_64.exe` directly with `-object rng-builtin` and `-netdev user` per [docs/SETUP.md](SETUP.md) |
| QEMU hangs at `Booting from ROM..` (Windows) | Use `-cpu max` instead of `-cpu qemu64` |
| `Corrupted MAC on input` on Windows `ssh`/`scp` | Pin `Ciphers aes128-ctr` and `MACs hmac-sha2-256` for `Host 127.0.0.1` in `%USERPROFILE%\.ssh\config` |
| Pasted commands skipped after `ssh` in `cmd.exe` (Windows) | Pass `-n` (`ssh -n -p %QNX_PORT% ...`) on non-interactive `ssh` calls |
| `OSError: [WinError 193]` when running `fault_synth.py` on Windows | Pass `--validator build\qnx_validator.bat --validator-mode replay` per [docs/SETUP.md](SETUP.md) |
| `REPLY-blocked process detected in pidin` showing `io-sock` or `dhcpcd` on Windows QEMU | Transient QNX networking IPC snapshot caught under software-emulated QEMU; verify zero `standin`/`demo_client`/`test_client`/`sensor_real` processes remain (current `tests/run_ci_suite.sh` filters `io-sock`, `dhcpcd`, and `io-usb-otg`) |
| `slay: command not found` or `/tmp/sensor_real: No such file` | You typed a `[QNX]` command on your laptop (`[HOST]`); `ssh` into the VM from **Terminal 2** first |
| `Usage: make deploy QNX_IP=<target-ip>` (Linux) | `TARGET_HOST` is empty in your current shell; set it per [docs/SETUP.md](SETUP.md) |
| `ssh` hangs or `No route to host` (Linux) | Re-check `ifconfig` and `ip link`; for IPv4 AutoIP run `sudo ip route replace <ip>/32 dev <bridge>` |
| `Connection refused` on Windows `ssh -p 2222` | Confirm QEMU booted (`Startup complete`) and `ifconfig` shows `vtnet0` `10.0.2.15` |
| `/dev/sensor0: No such file or directory` | `standin replay` is not running; check `pidin \| grep standin` |
| Replay reports `mismatches > 0` after client changes | Your client changed its call order or arguments; re-record the updated session with `standin record` |
| Suite fails on `synth_*` cases | Build `standin_host`, run `tools/fault_synth.py`, and copy `/tmp/synth_faults/*.yaml` to the VM |
| Security policy locked out SSH | Reboot the VM (runtime `secpolpush` is cleared on reboot) |
