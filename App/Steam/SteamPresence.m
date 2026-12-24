#import "SteamPresence.h"
#import "TMNFNative-Swift.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// Objective-C bridge between the C API and SteamPresenceFacade in
// App/Steam/SteamPresenceSupport.swift. The heavy work runs in Swift.
// No credential is logged here.

static NSString *tmnf_steam_string(const char *value) {
    if (value == NULL) {
        return @"";
    }
    NSString *text = [NSString stringWithUTF8String:value];
    return text ?: @"";
}

void steam_presence_set_credentials(const char *account, const char *password) {
    [SteamPresenceFacade setCredentialsWithAccount:tmnf_steam_string(account)
                                          password:tmnf_steam_string(password)];
}

void steam_presence_set_remember_password(int remember) {
    [SteamPresenceFacade setRememberPassword:remember != 0];
}

void steam_presence_start(void) {
    [SteamPresenceFacade start];
}

void steam_presence_stop(void) {
    [SteamPresenceFacade stop];
}

void steam_presence_set_game(uint64_t app_id, const char *name, int playing) {
    [SteamPresenceFacade setGameWithAppID:app_id name:tmnf_steam_string(name) playing:playing != 0];
}

void steam_presence_submit_guard_code(const char *code) {
    [SteamPresenceFacade submitGuardCode:tmnf_steam_string(code)];
}

void steam_presence_forget_saved_sign_in(void) {
    [SteamPresenceFacade forgetSavedSignIn];
}

int steam_presence_has_saved_sign_in(void) {
    return [SteamPresenceFacade hasSavedSignIn] ? 1 : 0;
}

const char *steam_presence_saved_account_name(void) {
    static char *nameBuffer = NULL;
    static pthread_mutex_t nameLock = PTHREAD_MUTEX_INITIALIZER;
    NSString *name = [SteamPresenceFacade savedAccountName] ?: @"";
    const char *utf8 = name.UTF8String ?: "";

    pthread_mutex_lock(&nameLock);
    free(nameBuffer);
    nameBuffer = strdup(utf8);
    char *result = nameBuffer;
    pthread_mutex_unlock(&nameLock);
    return result ? result : "";
}

int steam_presence_get_state(void) {
    return (int)[SteamPresenceFacade getState];
}

const char *steam_presence_status(void) {
    static char *buffer = NULL;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    NSString *line = [SteamPresenceFacade statusLine];
    const char *utf8 = line.UTF8String ?: "";

    pthread_mutex_lock(&lock);
    free(buffer);
    buffer = strdup(utf8);
    char *result = buffer;
    pthread_mutex_unlock(&lock);
    return result ? result : "";
}
