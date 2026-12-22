Inno Setup unpacking is in on `main` in commit `dab7819`. **Build unsigned IPA** passed (job 158011826131). Version is now **0.5.2 (7)**.

**What changed**
- Ported the Inno Setup 5.2.3 unpacker to C under `App/Core/TMNFInno.c` + `App/Core/lzma_dec.c`: detects the 7-Zip SFX + `idska32` slice (and direct Inno Setup installers), reads Block 0/Block 1, decompresses LZMA1, extracts the `{app}` file tree, extracts `d3dx9_30.dll` from the MSZIP CAB (using zlib), patches `nadeo.ini`, and builds `Config/checksum.txt`.
- The import flow now detects an Inno Setup installer and unpacks it into `Application Support/TMNFNative/Game/` instead of only copying it. The old file/folder copy paths are unchanged.
- A progress overlay is shown while unpacking: reading the installer, then done/total files and MB unpacked.
- After unpacking, startup looks for `Game/TmForever.exe` first, so it should no longer log `TmForever.exe not found; running synthetic import PE instead`. The synthetic import PE only runs when no real `TmForever.exe` is present.
- Existing x86, PE and Metal triangle simulator tests still pass, and CI is green.

**What you should see**
Import `tmnationsforever_setup.exe` again with **0.5.2 (7)**. The app should show the unpacking progress overlay, log `Inno Setup 5.2 installer detected`, the extracted file count and `Inno unpack PASS`, then `found TmForever.exe at Game/TmForever.exe` and run it. It should not say `TmForever.exe not found; running synthetic import PE instead`.

The 530 MB installer is not in CI, so the actual extraction still needs your iPhone check. If it fails, **Copy log** or **Export log** and paste it here.
