# Security Policy

## Supported Versions

| Version | Supported |
|---|---|
| `0.2.x` (`main`) | Yes |

## Security Model

- Stand-In virtual device nodes default to mode `0660` (`--mode`, `--uid`, `--gid` configurable).
- QNX Resource Manager processes (`record`, `replay`, `standin_proxy`) drop unneeded root abilities via `procmgr_ability()` after `resmgr_attach()`.
- Optional runtime QNX `secpol` confinement is provided in `secpol/standin.pol`.
- Test artifact directories use `mkdtemp()` (`0700`) and `O_CREAT | O_EXCL`.

## Reporting a Vulnerability

Please report security issues privately by opening a GitHub Security Advisory on the repository rather than filing a public issue with exploit details.
