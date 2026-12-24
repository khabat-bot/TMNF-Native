#ifndef TMNF_STEAM_PRESENCE_H
#define TMNF_STEAM_PRESENCE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Steam "playing" presence for the game layer.
///
/// The shell signs in to a separate Steam account (password flow with Steam
/// Guard when Steam asks for it), keeps a Steam CM session alive, and tells
/// Steam that the account is playing the game. Nothing here needs the user
/// until `steam_presence_start()` is called after credentials are set.
///
/// The password is kept in memory only. It goes to the Keychain only when
/// `steam_presence_set_remember_password(1)` is called. It is never logged,
/// never written to UserDefaults, and only sent to Steam's HTTPS login
/// endpoint over TLS, encrypted with Steam's RSA key.

typedef enum {
    STEAM_PRESENCE_IDLE = 0,
    STEAM_PRESENCE_SIGNING_IN = 1,
    STEAM_PRESENCE_GUARD_REQUIRED = 2,
    STEAM_PRESENCE_ONLINE = 3,
    STEAM_PRESENCE_PLAYING = 4,
    STEAM_PRESENCE_RETRYING = 5,
    STEAM_PRESENCE_FAILED = 6
} steam_presence_state;

/// Set the Steam account name and password (in memory).
/// Pass NULL or an empty string to clear the account name or password.
void steam_presence_set_credentials(const char *account, const char *password);

/// 1: keep the password in the app's Keychain (this device only).
/// 0: delete the saved password from the Keychain. Default is 0.
void steam_presence_set_remember_password(int remember);

/// Start the sign-in and keep-alive session.
void steam_presence_start(void);

/// Clear the playing status (if set), log off and close the connection.
void steam_presence_stop(void);

/// Set the game shown as "playing". Call with playing = 0 when the game stops.
/// app_id 11020 and name "TrackMania Nations Forever" is the TMNF entry.
void steam_presence_set_game(uint64_t app_id, const char *name, int playing);

/// Give the Steam Guard code when the state is STEAM_PRESENCE_GUARD_REQUIRED.
void steam_presence_submit_guard_code(const char *code);

/// Delete the saved refresh token (the account name stays for prefill) and
/// log off. The next launch asks for a Steam Guard code again.
void steam_presence_forget_saved_sign_in(void);

/// 1 when this device has a saved refresh token that can sign in without a
/// Steam Guard code.
int steam_presence_has_saved_sign_in(void);

/// Account name of the saved sign-in (or an empty string). Never the token.
const char *steam_presence_saved_account_name(void);

/// Current state; one of the steam_presence_state values.
int steam_presence_get_state(void);

/// Short status line for logs or the screen. Safe to call from any thread.
/// The returned pointer is valid until the next call to this function.
const char *steam_presence_status(void);

#ifdef __cplusplus
}
#endif

#endif
