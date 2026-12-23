import SwiftUI

@main
struct TMNFNativeApp: App {
    var body: some Scene {
        WindowGroup {
            if GameScreenFeature.isEnabled {
                GameScreenView()
            } else {
                ContentView()
            }
        }
    }
}
