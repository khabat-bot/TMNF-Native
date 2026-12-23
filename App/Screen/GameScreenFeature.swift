import Foundation

/// Switch for the game screen shell.
///
/// `TMNFNativeApp` shows `GameScreenView` while `isEnabled` is `true` and the
/// old import/log screen (`ContentView`) when it is `false`. No other change
/// is needed to switch back.
enum GameScreenFeature {
    static let isEnabled = true
}
