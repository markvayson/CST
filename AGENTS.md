# CSCSecure Agent Notes

## Release checklist

When asked to "push", "release", or "publish" a new version, follow this checklist.

### 1. Update version
- Edit `CSCSecure/version.h`:
  - `CSC_VERSION_MAJOR`
  - `CSC_VERSION_MINOR`
- Use semantic/simple versioning already used by the app (e.g. `6.2` -> `6.3`).

### 2. Verify build
- Build before tagging:
  - `msbuild CSCSecure/CSCSecure.vcxproj /p:Configuration=Debug /p:Platform=x64 /m /nologo /v:minimal`
- Known pre-existing build blockers may exist in `ConfirmDialog.cpp` / `Inventory.cpp`; report them clearly if they block a full build.

### 3. Commit and push
- Stage relevant files only unless the user explicitly asks to push everything.
- Commit message format:
  - `Release vX.Y: <short summary>`
- Push `master`:
  - `git push origin master`

### 4. Tag and GitHub release
- Create/move tag to the latest release commit:
  - `git tag -a vX.Y -m "vX.Y"`
  - `git push origin vX.Y`
- If retagging is needed:
  - `git tag -d vX.Y`
  - `git tag -a vX.Y -m "vX.Y" <commit>`
  - `git push origin vX.Y --force`
- Create or update GitHub release:
  - `gh release create vX.Y --title "vX.Y" --notes-file <notes-file>`
  - or `gh release edit vX.Y --notes-file <notes-file>`
- Confirm release body is not empty: `gh release view vX.Y --json body --jq .body`

### 5. Release notes style (beginner-friendly)
Keep notes short and easy to read. Avoid long technical sentences. Preferred format:

```md
## What's new in vX.Y

- **Short title**: One simple sentence.
- **Short title**: One simple sentence.
```

Example:

```md
## What's new in v6.2

- **Auto update check**: CSCsecure checks for new updates once a day.
- **Check for Updates button**: You can manually check for updates anytime.
- **Update popup**: Shows the new version, date, and what changed.
- **Easy install**: Click Update Now to download and install the new version.
- **Cleaner layout**: System Controls are now in 2 columns and easier to read.
```

### 6. Update website update JSON (required for in-app updater)
The app checks `https://comtech.ae/tools/data/tools_data.json`. After releasing, remind the user to update the `markvayson/CST` entry on comtech.ae:

```json
"latest": "vX.Y",
"date": "Mon DD, YYYY",
"download_url": "downloads/CSCsecure-vX.Y.exe",
"versions": {
  "vX.Y": {
    "url": "https://github.com/markvayson/CST/releases/tag/vX.Y",
    "notes": "- Short point 1\n- Short point 2"
  }
}
```

- `download_url` must point to the actual EXE uploaded to `https://comtech.ae/tools/downloads/`.
- Keep `notes` short and beginner-friendly; the in-app dialog displays plain text.

### 7. CI / workflow
- Tag push triggers `.github/workflows/release.yml` ("Build and Release CSCsecure").
- Workflow builds `CSCSecure.slnx` (Release x64) and uploads `x64/Release/CSCsecure.exe` to the GitHub release.
- If a workflow run needs rerun after retagging, delete/re-push the tag or rerun from GitHub Actions.

### 8. Local update testing
- For testing update detection locally, temporarily set `CSCSecure/version.h` to an older version, rebuild, then open **App Settings** and click **Check for Updates**, or delete `%LOCALAPPDATA%\CSCsecure\update_state.json`.
- Revert `version.h` before committing/releasing.
