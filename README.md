# TMNF-Native

TMNF-Native is a native iOS **emulator app**. It runs the original Windows game, `TmForever.exe` (**TrackMania Nations Forever 2.11.26**), on the iPhone. It uses a 32-bit x86 interpreter and an arm64 JIT, and its own C code for the Windows, DirectX 9 and audio calls.

The x86 core, the x86 translator and the Windows side come from [tmnf-wasm](https://github.com/rstreefland/tmnf-wasm) by **rstreefland** (Rhys Streefland), the browser version of the emulator. All credit for that work goes to him.

The game itself is **not** in this repo. You must own TrackMania Nations Forever on Steam and import your own `TmForever.exe` or game files. The repo does not include game files or Steam content.

Version: **0.16.75** (build 105)

## Get the unsigned IPA

1. Open the [Actions](https://github.com/khabat-bot/TMNF-Native/actions) tab.
2. Open the latest successful **Build unsigned IPA** run on `main`.
   (If there is no run yet, open the workflow and select **Run workflow** on `main`.)
3. Download the artifact **TMNF-Native-unsigned-ipa**.
4. Unzip the downloaded file. You get `TMNF-Native-unsigned.ipa`.

The IPA is unsigned. You must sign it with your Apple ID before iPhone will install it.

## Sideload on iPhone with StikDebug

You need an iPhone with iOS 16.4 or newer, a free Apple ID, and your own game files.

1. Install a sideloading tool that signs apps with your Apple ID, for example SideStore, AltStore, or Sideloadly. Follow its setup guide.
2. Sign and install `TMNF-Native-unsigned.ipa` with your Apple ID.
3. Install [StikDebug](https://github.com/StikDebug/StikDebug/releases) and follow its guide to set up a pairing file for your iPhone.
4. Start TMNF-Native **from StikDebug**. StikDebug starts the app with the JIT (the fast code engine) turned on. If you start the app from the home screen, the JIT is off and the emulator uses the slower interpreter.
5. On the first start, open **Menu → Game files** and import your game installer (`tmnationsforever_setup.exe`), `TmForever.exe`, or game folder. Then press **Start**.

**7-day limit:** with a free Apple ID, the signed app works for 7 days. Sign and install it again (or refresh it in your sideloading tool) before it expires. A paid Apple Developer account is not required.

## What works now

- The app builds and installs on iPhone. The emulated game reaches its main menu.
- Creating a player profile.
- The Nations campaign (White levels) menu opens, and track A01 loads.
- Online play over the internet: sign in with a Nadeo account, see the server list, join multiplayer servers and race with other players.
- Game menus and frames render through Metal, including translated D3D9 shaders.
- On-screen touch controls, cursor mode (like a laptop touchpad), and an on-screen keyboard. The control layout, size, fade and position can be edited and are saved.
- The game screen: Start/Stop, and a Menu with Edit controls, Frame rate, Game files, Startup executable, Steam, Log, Diagnostics and Sound. Frame rate cap and an optional FPS overlay are available.
- Game files import (installer, `TmForever.exe`, or folder) into `Documents/TMNFNative/Game`, visible in the Files app.
- Choose which .exe Start runs from **Menu → Startup executable** (for example `TmForever.exe` or `TmForeverLauncher.exe`). Starting `TmForeverLauncher.exe` now shows the real Windows launcher window in the app (its title bar, launcher image, buttons, check boxes, combo boxes, edit fields, tabs and property pages); Configure opens the launcher's Configuration and Advanced Settings dialogs so graphics options (fullscreen, resolution, quality, advanced tabs) can be changed and saved before Play hands off to the game. Tapping an edit field opens an input bar with Done, and tapping elsewhere closes the keyboard.
- The native arm64 JIT when the app is launched through StikDebug, with a slower interpreter fallback.
- Audio is implemented (OpenAL on AVAudioEngine), with a 440 Hz sound test in the app.

## What is not done yet

- **Steam "playing" status is not connected yet.** A Steam sign-in sheet exists, but the game does not send playing status when it starts.
- Only boot to the main menu, profile creation, and loading a challenge are reported in the docs. Full gameplay is not confirmed yet.
- The app is not on the App Store. Only the unsigned IPA build is provided.

## Ask a question or report a problem

Open an issue: https://github.com/khabat-bot/TMNF-Native/issues

Please include the app version (0.16.75), your iPhone model and iOS version, and the log from the app (**Menu → Log → Export**). Do **not** attach game files, `TmForever.exe`, installers, or Steam account details.

## How it works

Read [ARCHITECTURE.md](ARCHITECTURE.md) for a short overview.

AI agents and developers: read [AGENTS.md](AGENTS.md). The technical detail, build rules and history moved to [docs/agents/](docs/agents/).
