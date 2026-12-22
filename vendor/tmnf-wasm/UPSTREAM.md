# Upstream source

- Repository: https://github.com/rstreefland/tmnf-wasm
- Author: rstreefland (Rhys Streefland)
- Vendored from `main` at commit `b339ac4399c1fb259115e7d7388a08216be73058` (2026-12-14), the latest commit when this copy was taken on 2026-12-22.

This directory is a source-only reference copy of the browser port. It is here so the native port can read the x86 core, shader translation, Win32 HLE and file layout without depending on the network.

Only `package.json`, `public/` and `src/` were copied. There are no game executables, installers, Steam files, `node_modules` or build outputs here. The upstream `README.md` is kept unchanged as `README.md`.

The browser runtime in this directory is not built into the iOS app. The native app will reuse its C x86 core and port the behaviour of its JavaScript runtime behind native iOS APIs.
