Installer detection is fixed on `main` in commit `b5135a3`. **Build unsigned IPA** passed (job 158021355113). Version is now **0.5.3 (8)**.

**What changed**
- Import now starts security-scoped access on the picked file **before** detection, so the C `fopen` in `tmnf_inno_is_installer` can actually read the 530 MB setup file.
- Detection now logs what it sees: `[import] detect tmnationsforever_setup.exe: size=... first16=... last16=... 7zOff=... rdlOff=... idska=... slice=0x... binSize=... branch=...` and `[import] detection: isInstaller=... likelySetup=...`. Offsets are 64-bit (`fseeko`/`ftello`), so the `idska32` slice is read past 2 GB correctly. The branch can be `7z-sfx+idska32`, `7z-sfx-no-idska32`, `standalone-rdlpts` or `unknown`.
- Setup-like file names (`tmnationsforever_setup`, `inno`, or ending `setup.exe`) are unpacked even if detection returns false.
- If `Game/tmnationsforever_setup.exe` already exists from the earlier 0.4.0 import, it is removed before unpacking, so the old copy no longer blocks detection or extraction.
- Unpacking now logs `[import] unpack PASS: files=... bytes=...` or `[import] unpack FAILED: <last Inno log line>` before the `[inno] ...` lines.

**What you should see**
Import `tmnationsforever_setup.exe` again with **0.5.3 (8)**. The log should show `[import] detect tmnationsforever_setup.exe: size=530600781 ... branch=7z-sfx+idska32` (or another named branch), `[import] detection: isInstaller=true likelySetup=true`, optionally `[import] removed old copied installer from Game`, the unpack progress overlay, then `[import] unpack PASS: files=... bytes=...` followed by `[inno] ...` lines and `[import] found TmForever.exe at Game/TmForever.exe`. If unpacking fails, it will now say `[import] unpack FAILED: <reason>` instead of staying silent, and the `[inno]` lines show where it stopped.

The 530 MB installer is not in CI, so the actual extraction still needs your iPhone check. Paste the log here if it fails.
