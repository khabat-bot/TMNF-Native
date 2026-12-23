**Step A complete.** PR #2 (`buffy/input-ui`, `App/Input/`) and PR #3 (`buffy/audio`, `App/Audio/`) are merged into `main`. Merge commit `17f6117`; the follow-up `48d10b8` excludes `App/Audio/README.md` and `App/Input/README.md` from bundle resources so XcodeGen does not produce two `README.md` outputs. **Build unsigned IPA** passed on `48d10b8` (job 158325677518). Version stays **0.8.1 (12)**.

What printed: the simulator test step is green with the merged Input/Audio layers and the existing tests (Metal synthetic triangle, D3D9 synthetic textured draw, Win32 FLS double-read, audio self-test, startup, PE self-test) all passing. Both folders are intact; bridging header includes `Audio/TMNFAudio.h`; `App/Input/` is untouched.

**Next:** Step B — the FLS round-trip fix, return values in the last-20 lines, per-caller-EIP loop guard, lookup-name logging at `0x00B2C200`/`0x00B2C1F0`/`0x00B2C210`, and the XCTest target's FLS test.
