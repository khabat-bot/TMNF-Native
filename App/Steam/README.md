# Steam presence

`App/Steam/` lets the game show "playing TrackMania Nations Forever" on a
**separate Steam account**. The old app (`khabat-bot/TMNF-iOS`) had this
working; this is a new, smaller implementation of the same flow for this port.

Credit: the protocol flow, message field numbers and reconnection behaviour
follow the SwiftSteam code in Madeira (github.com/willfaust/Madeira, by
Jfishin and 125hz; connection recovery adapted there from kuscholar/iDeck) as
used by the old app, and the presence message of rstreefland's tmnf-wasm. The
code here is written for this port; no GPL-only file is copied.

## What the API is

`SteamPresence.h` (C, callable from the game layer; also included in the
bridging header):

```c
void steam_presence_set_credentials(const char *account, const char *password);
void steam_presence_set_remember_password(int remember);
void steam_presence_start(void);
void steam_presence_stop(void);
void steam_presence_set_game(uint64_t app_id, const char *name, int playing);
void steam_presence_submit_guard_code(const char *code);
int  steam_presence_get_state(void);
const char *steam_presence_status(void);
```

States (`steam_presence_get_state()`): `STEAM_PRESENCE_IDLE` (0),
`SIGNING_IN` (1), `GUARD_REQUIRED` (2), `ONLINE` (3), `PLAYING` (4),
`RETRYING` (5), `FAILED` (6). `steam_presence_status()` returns a short text
line for the log or the screen.

Typical use by the game layer:

```c
steam_presence_set_credentials("account", "password");
steam_presence_start();
/* when the game session is running: */
steam_presence_set_game(11020, "TrackMania Nations Forever", 1);
/* when the game stops: */
steam_presence_set_game(11020, "TrackMania Nations Forever", 0);
steam_presence_stop();
```

If Steam asks for a Steam Guard code, the state becomes `GUARD_REQUIRED`.
Read the code from the user later, then call
`steam_presence_submit_guard_code("ABCDE")`.

## Files

- `SteamPresence.h` / `SteamPresence.m`: the C API and the Objective-C bridge.
- `SteamProtocol.swift`: protobuf writer/reader, error values, hex helper.
- `SteamMessages.swift`: message ids, wire codec, login and presence message
  builders, local IP helper.
- `SteamTransport.swift`: HTTPS and WebSocket transports (replaced by stubs
  in tests).
- `SteamAuthClient.swift`: password sign-in over HTTPS
  (`IAuthenticationService` on `api.steampowered.com`): RSA key, password
  encryption, begin, Steam Guard code, poll for tokens.
- `SteamCMClient.swift`: Steam CM WebSocket session: server list, WebSocket
  with `steamdataport`, ClientHello, ClientLogon with the refresh token,
  heartbeat, `CMsgClientGamesPlayed` (EMsg 742), ClientLogOff.
- `SteamPresenceSupport.swift`: status box, Keychain password store,
  reconnect loop and the Objective-C facade.
- `SteamPresenceRuntime.swift`: credentials, start/stop, guard hook,
  keep-alive, playing update, reconnect use.

## What the user must supply later

1. **Steam account name** of the separate Steam account (not the main one).
2. **Password** of that account.
3. **Steam Guard code** when Steam asks for it (email or Steam mobile app
   code), or approval in the Steam mobile app.

Nothing needs the user right now; the presence is not started by the app yet.

## Safety notes

- Use a **separate Steam account**. Do not use the main account.
- The password is kept **in memory only**. It goes to the app's Keychain only
  when `steam_presence_set_remember_password(1)` is called (this device only,
  available while unlocked). It is never written to UserDefaults, never logged
  and never put in a file.
- The password is encrypted with Steam's RSA public key before it leaves the
  device. It is sent only to `https://api.steampowered.com` (login) over TLS.
  The CM connection is `wss://` (TLS).
- The account name is saved in UserDefaults to prefill the field (not a
  secret), as in the old app.
- Status lines and logs never contain the password, tokens or Steam Guard
  codes.

## Tests

`AppTests/SteamPresenceTests.swift` uses stub transports; no test opens a
socket. It checks: the login request is built from a fixed account name and
password, the encrypted password is not the plain text, the playing message
carries the app id and game name, wrong password is reported, the Steam Guard
prompt is reported, and the reconnect loop waits 30 seconds and stops after 5
tries.

## Not wired yet

- No screen uses the API yet (the game screen top bar and a credential panel
  can call it later).
- The game layer does not call `steam_presence_set_game` when the game runs;
  the game start command is still not wired in `App/Screen/`.
- Live Steam sign-in (real account, Steam Guard, CM servers) is not tested
  here and needs a real device and a real separate account.
