# CSCsecure

CSCsecure is a Windows desktop system hardening and maintenance utility built by Mark Christian Vayson. It gives IT admins and technicians a simple dashboard to audit common security settings, and apply fixes.

## Highlights

- **Security controls dashboard** - Audit and secure key Windows and application settings with one click.
- **Secure Controls** - Apply multiple selected hardening actions in one pass.
- **Built-in maintenance tools** - Collect inventories, scan large files, manage event logs, install Office 2024, and more.
- **Auto update checks** - Checks for updates once a day and lets you install updates from inside the app.
- **Native Win32 app** - Lightweight C++ Windows application with a dark, custom UI.

## Install

Download and install CSCsecure using PowerShell:

```powershell
irm comtech.ae/secure | iex
```

## Security Controls

CSCsecure monitors and manages these controls:

| Control | What it does |
|---|---|
| **Bluetooth Adapter** | Audits Bluetooth status and can enable/disable the adapter. Warns if connected Bluetooth devices are detected before disabling. |
| **Wi-Fi Network Adapter** | Audits Wi-Fi status and can enable/disable the adapter. |
| **SMB Server Protocols** | Checks SMBv1 and can harden SMB server protocol settings. Includes an inspector view. |
| **Shared Network Printers** | Detects shared printers / remote printer RPC exposure and can secure printer sharing settings. |
| **Shared Network Folders / Files** | Detects shared folders and can unshare network folders. |
| **SSL / TLS & Ciphers** | Checks TLS/SSL hardening status and can apply secure cipher/protocol settings. Supports IISCrypto inspection. |
| **Browser Account Login** | Locks or unlocks browser account sign-in via policy. |
| **Browser Password Lock** | Locks browser password saving, detects saved credentials, and can purge saved browser passwords. |
| **Local User Accounts** | Audits local account posture and can secure local user account settings. Opens Local Users and Groups for inspection. |
| **Network Security Policies** | Checks NTLMv2/SMB signing hardening and can enforce stronger network security policies. Opens Group Policy for inspection. |
| **WinRAR Archiver** | Detects installed WinRAR version, flags outdated versions, and can install/update WinRAR. |

## Tools

The sidebar includes quick-access tools:

- **Secure Controls** - Select and enforce multiple non-secured controls.
- **Collect Inventories** - Collect software/asset/control inventory data and export CSV files.
- **Credentials** - Open available drives for credential-related review/search workflows.
- **Windows Update** - Open Windows Update settings.
- **Windows Features** - Open Windows optional features.
- **Office 2024** - Install Microsoft Office 2024 using the Office Deployment Tool workflow.
- **Large Files** - Scan for large files and manage cleanup.
- **Event Log Setup** - Manage core Windows Event Logs, apply defaults, and clear logs.
- **App Settings** - View app version, creator, release notes, and check for updates.
- **Restart Device** - Restart the computer after applying changes.

## Updates

CSCsecure includes an in-app updater:

- Automatically checks for updates once every 24 hours.
- Manual check via **App Settings > Check for Updates**.
- Shows current version, latest version, release date, and cumulative release notes.
- Downloads the update, replaces the app EXE through a helper script, and restarts CSCsecure.


## Requirements

- **OS:** Windows 10/11 (x64 recommended)
- **Privileges:** Administrator rights are recommended for security hardening actions
- **Build tools:** Visual Studio 2022+ with MSBuild and C++ Desktop Development workload

## Build

### Visual Studio / MSBuild

Build the solution from the repository root:

```powershell
msbuild CSCsecure.slnx /p:Configuration=Release /p:Platform=x64
```

Debug build:

```powershell
msbuild CSCSecure/CSCSecure.vcxproj /p:Configuration=Debug /p:Platform=x64 /m /nologo /v:minimal
```

The Release workflow produces:

```text
x64/Release/CSCsecure.exe
```

## Release

Releases are published on GitHub. Pushing a `v*` tag triggers the GitHub Actions workflow in `.github/workflows/release.yml`, which builds the Release x64 binary and uploads `CSCsecure.exe` to the GitHub release.

For the internal release checklist, see [AGENTS.md](AGENTS.md).

## Project Structure

```text
CST/
├── .github/workflows/        # CI/release workflow
├── CSCSecure/                # Main Win32 C++ source
│   ├── CSCsecure.cpp         # App entry point
│   ├── ui.cpp                # Main UI and security control wiring
│   ├── Sidebar.cpp           # Sidebar tools/actions
│   ├── AppUpdate.cpp         # Auto/manual update logic
│   ├── Inventory.cpp         # Inventory collection/export
│   ├── LargeFileScanner.cpp  # Large file scanner
│   ├── EventLogManager.cpp   # Event log management
│   └── ...                   # Feature modules
├── CSCsecure.slnx            # Visual Studio solution
└── AGENTS.md                 # Release checklist / agent notes
```

## Notes

- CSCsecure makes system-level changes. Review each action before applying it in production environments.
- Some features depend on Windows components, policies, or third-party tools being available on the target machine.
- Office 2024 installation uses the Microsoft Office Deployment Tool workflow.

## License

This project is licensed under the [MIT License](LICENSE).
