Step 4 is done on `main` in commit `ba20685`. The arm64 simulator synthetic import-PE test passed, and **Build unsigned IPA** passed (job 157964806345). Artifact: **`TMNF-Native-unsigned-ipa`** (`TMNF-Native-unsigned.ipa`).

**What I did**
- Added **Import game files** in the app. It opens the iOS file picker for a file or a folder and copies the selection into the app's private `Application Support/TMNFNative/Game` folder. It never exposes that folder back to the Files app. The log shows the imported name, byte size and private destination. **Export log** writes the current log to a text file and opens the share sheet.
- Added the Win32 startup layer in C under `App/Core/TMNFWin32.c`, following `vendor/tmnf-wasm/src/runtime/win32.js`: heap/virtual memory, file open/read/write, registry, timing/sleep, module/export lookup, thread basics, and a user32 subset for window creation and the message loop.
- Extended the PE loader to parse import tables, resolve every import to a thunk, patch the IAT, and log each resolved import. The synthetic test PE now has a stubbed import table with `KERNEL32.dll!GetTickCount` (implemented) and `MISSING.dll!MissingCall` (unimplemented).
- When a missing Win32 call is hit, the app logs the call name, its arguments and the last 20 calls, then stops cleanly with `STOP_UNIMPL`. It does not fake a return value.
- If an imported `TmForever.exe` is found, the app loads and runs it through this path. With no imported file, it runs the synthetic import PE, so CI stays green. Version is now **0.4.0 (4)**.

**What the log prints (synthetic path)**
```
PE parsed: i386 PE32, preferredBase=0x00400000, imageBase=0x00500000, entry=0x00501000, sections=3, imageSize=0x00004000, relocations=2
import resolved: KERNEL32.dll!GetTickCount -> thunk 0x01800000
import resolved: MISSING.dll!MissingCall -> thunk 0x01800008
Win32 call #1 KERNEL32.dll!GetTickCount args=() eax=0x00001111
Win32 call #2 MISSING.dll!MissingCall args=(0x00002222,0x00001111,0x019FFFF0,0x00000000,0x00000000,0x00000000,0x00000000,0x00000000) eax=0x00001111
missing Win32 call: MISSING.dll!MissingCall args=(...)
last 20 calls:
  #1 KERNEL32.dll!GetTickCount ...
  #2 MISSING.dll!MissingCall ...
Startup PASS (synthetic import PE): imports=2 implemented=1 calls=2 missing=1 stop=2 eip=0x01800008 instructions=6
```

**What you need to do with your game files**
Install the new IPA, tap **Import game files**, and choose either `TmForever.exe` or the game folder. The app will copy it into its private `Game` folder. If it finds `TmForever.exe`, it will load and run it and log every resolved import and Win32 call it reaches; Export log lets you send that text file out.

Next step: Direct3D 9 to Metal.
