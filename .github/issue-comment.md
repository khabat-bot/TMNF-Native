Step 3 is done on `main` in commit `036e6ae`. The arm64 simulator PE test passed, and **Build unsigned IPA** passed (job 157944842161). Artifact: **`TMNF-Native-unsigned-ipa`** (`TMNF-Native-unsigned.ipa`).

**What I did**
- Added a small PE32 x86 loader in C (`App/Core/TMNFPeLoader.c`): MZ/PE checks, i386 + PE32 checks with clear refusal messages, section mapping into guest memory, preferred-base handling, HIGHLOW base relocations, and entry-point lookup. There is no `TmForever.exe` or game content in the repo.
- Fed the CPU from the loader: EIP is set to the entry point, the stack is set up, and the interpreter runs. An unimplemented Win32 thunk call stops cleanly with `STOP_YIELD` and logs its number and arguments.
- Added a 2 KB hand-built synthetic PE (built in C, not a game blob) whose entry point does `mov eax,0x1111; mov ebx,0x2222; mov ecx,0x3333; mov edx,0x4444; call dword [win32 stub]; jmp $`. It is loaded at a forced base so the one HIGHLOW relocation is exercised, then the first Win32 stub call is logged.
- Added the PE self-test to the XCTest target and the in-app Log panel. Version is now **0.3.0 (3)**.

**What the log prints**
```
PE parsed: i386 PE32, preferredBase=0x00400000, imageBase=0x00500000, entry=0x00501000, sections=3, imageSize=0x00004000, relocations=1
HLE call #0 (unimplemented): eax=0x00001111 ebx=0x00002222 ecx=0x00003333 edx=0x00004444 return=0x0050101A esp=0x003FEFFC
PE refused: missing PE\0\0 signature at 0x00000040
PE self-test PASS: loaded=1 entry=reached HLE=#0 args=(0x00001111,0x00002222,0x00003333,0x00004444) stop=7 instructions=5
Bad PE refused: yes (missing PE\0\0 signature logged above)
```

**What I need from you**
Please install the new unsigned IPA and confirm it shows **Version 0.3.0 (3)** with the PE self-test PASS lines in the Log panel.

Next step: run the user-supplied `TmForever.exe` through this PE loader and log its first real Win32 imports.
