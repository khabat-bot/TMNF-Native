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
The status line names the kind Steam offered (email code, code type 2, or
Steam mobile app code, code type 3). Read the code from the user later, then
call `steam_presence_submit_guard_code("ABCDE")`. The code is sent with the
code type `begin` offered, while the poll keeps running. When Steam asks for
approval in the Steam mobile app instead, the state stays `SIGNING_IN` and
the status line shows "Waiting for approval in the Steam mobile app".

## Saved sign-in

After a successful sign-in the refresh token and account name are stored in
the iOS Keychain (this device only, available when unlocked). On the next
launch the Steam sheet signs in to the CN without a Steam Guard code; when
Steam rejects the token it is deleted and the normal guard-code sign-in runs.
The Sign Out and Forget Saved Sign-In button deletes the token (the account
name stays for prefill). The token is never logged, never written to
UserDefaults or a plain file.

## Log lines

Every sign-in step writes one short line to the game screen Log panel
(`GameScreenBridge.shared.model?.appendLog`, prefixed `[steam]`):

- `begin: signing in as ...`, `begin: confirmations=[3,4] ...`, `begin: guard kind=...`
- `guard: sending code type=3 (Steam mobile app)`,
  `UpdateAuthSessionWithSteamGuardCode: HTTP 200 x-eresult=1`
- `poll 1: no tokens yet`, `poll 2: tokens received account=...`
- `CM: connecting host:port`, `CM: socket open ...`, `CM: frame EMsg=...`,
  `CM: frame EMsg=1 -> inner 751 (...)`, `CM: multi unpacked N inner message(s) ...`,
  `CM: dropped a multi frame that did not unpack: <reason>; body ... starts ...`,
  `CM: logged on as ...`, `CM: logging off`
- `CM: server N of M failed (reason)` for each server that does not answer,
  then `CM: connected on server N of M` when one does
- `failed: ...` with Steam's error, for example "Steam did not accept the
  code. Check the code and try again." or "Steam did not answer in time.
  Try again."

The CM step tries up to 8 directory servers, spread over datacenters (so the
first tries are not all in one), with an 8 second logon timeout per server.
When none answer, the sign-in fails with "could not reach a Steam connection
server (tried N). Check your network and try again." instead of staying on
"connecting to Steam". Every incoming frame id is logged for the first few
frames, so the next phone log shows whether a server answers at all.

Steam's real error (wrong code, expired session, rate limit, HTTP status)
fails the sign-in at once instead of leaving the status on "checking". The
poll gives up after 5 minutes with the timeout line. The password, tokens
and Steam Guard codes are never logged.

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
  heartbeat, `CMsgClientGamesPlayed` (EMsg 742), ClientLogOff. TLS carries
  the encryption; a wss CM needs no channel handshake. Logon answers and
  other pushes arrive in `CMsgMulti` (EMsg 1) batches, which are unpacked;
  a batch with `size_unzipped` set is gzip (zlib is accepted too). A failed
  unpack logs the reason, the body bytes and the inner size fields.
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
  codes. The log does carry the sign-in steps (guard kinds offered, HTTP
  status and `x-eresult` of the calls, each poll result, CM connect).

## Tests

`AppTests/SteamPresenceTests.swift` uses stub transports (and a fake CM
socket for the runtime flow); no test opens a socket. It checks: the login
request is built from a fixed account name and password, the encrypted
password is not the plain text, the playing message carries the app id and
game name, wrong password is reported, the Steam Guard prompt is reported
with the offered code kinds (email 2, Steam mobile app 3, app approval),
the guard code request carries the offered code type, wrong code, rate limit
and expired session are reported at once, pending approval returns tokens
when approved, the poll times out with a clear line, the runtime shows
"Waiting for approval in the Steam mobile app", the runtime fails fast on a
wrong code, the log lines hold no password, tokens or code, and the
reconnect loop waits 30 seconds and stops after 5 tries.

## Not wired yet

- No screen uses the API yet (the game screen top bar and a credential panel
  can call it later).
- The game layer does not call `steam_presence_set_game` when the game runs;
  the game start command is still not wired in `App/Screen/`.
- Live Steam sign-in (real account, Steam Guard, CM servers) is not tested
  here and needs a real device and a real separate account.
