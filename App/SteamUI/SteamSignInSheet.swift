import SwiftUI

/// Sheet for signing in to a separate Steam account for "playing" presence.
///
/// The password is entered in a `SecureField`, kept out of all logs, and is
/// saved to the Keychain only when the user enables Remember password (off by
/// default). A saved refresh token signs in again without a Steam Guard code.
struct SteamSignInSheet: View {
    @ObservedObject var model: SteamSignInModel
    @FocusState private var guardFocused: Bool

    var body: some View {
        TMNFSheetScaffold(title: "Steam") {
            statusCard
            accountCard
            if model.isGuardRequired {
                guardCard
            }
            sessionCard
            footer
        }
        .onAppear {
            model.startPolling()
            model.resumeSavedSignInIfAvailable()
        }
        .onDisappear {
            model.stopPolling()
        }
        .onChange(of: model.isGuardRequired) { required in
            if required {
                guardFocused = true
            }
        }
    }

    // MARK: Cards

    private var statusCard: some View {
        VStack(alignment: .leading, spacing: 8) {
            TMNFSectionHeader(title: "Status")
            HStack(alignment: .top, spacing: 8) {
                if model.isConnecting {
                    ProgressView()
                        .tint(TMNFTheme.accent)
                } else {
                    Image(systemName: statusIcon)
                        .foregroundStyle(statusTint)
                }
                Text(model.statusText.isEmpty ? "Steam presence: idle" : model.statusText)
                    .font(.footnote.monospaced())
                    .foregroundStyle(model.state == .failed ? TMNFTheme.danger : TMNFTheme.textPrimary)
                    .textSelection(.enabled)
                    .accessibilityIdentifier("steam.statusText")
            }
        }
        .tmnfCard()
    }

    private var accountCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            TMNFSectionHeader(title: "Account")

            TextField("Account name", text: $model.accountName)
                .textContentType(.username)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled(true)
                .keyboardType(.asciiCapable)
                .submitLabel(.next)
                .disabled(model.fieldsDisabled)
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap)
                .background(fieldBackground)
                .accessibilityIdentifier("steam.accountField")

            SecureField("Password", text: $model.password)
                .textContentType(.password)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled(true)
                .submitLabel(.go)
                .disabled(model.fieldsDisabled)
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap)
                .background(fieldBackground)
                .accessibilityIdentifier("steam.passwordField")
                .onSubmit {
                    model.connect()
                }

            Toggle("Remember password", isOn: $model.rememberPassword)
                .tint(TMNFTheme.accent)
                .disabled(model.fieldsDisabled)
                .frame(minHeight: TMNFTheme.minTap)
                .accessibilityIdentifier("steam.rememberToggle")

            Text("Use a separate Steam account, not your main one. When Remember password is off, the password stays in memory only. A saved sign-in lives in this device's Keychain.")
                .font(.footnote)
                .foregroundStyle(TMNFTheme.textTertiary)
        }
        .tmnfCard()
    }

    private var guardCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            TMNFSectionHeader(title: "Steam Guard")
            Text("Enter the Steam Guard code from your email or Steam mobile app.")
                .font(.footnote)
                .foregroundStyle(TMNFTheme.textSecondary)

            TextField("Steam Guard code", text: $model.guardCode)
                .textContentType(.oneTimeCode)
                .textInputAutocapitalization(.characters)
                .autocorrectionDisabled(true)
                .keyboardType(.asciiCapable)
                .submitLabel(.send)
                .focused($guardFocused)
                .padding(.horizontal, 12)
                .frame(minHeight: TMNFTheme.minTap)
                .background(fieldBackground)
                .accessibilityIdentifier("steam.guardCodeField")
                .onSubmit {
                    model.submitGuardCode()
                }

            Button("Submit code") {
                model.submitGuardCode()
            }
            .buttonStyle(.tmnfPrimaryFull)
            .disabled(!model.canSubmitGuardCode)
            .accessibilityIdentifier("steam.submitGuardButton")
        }
        .tmnfCard()
    }

    private var sessionCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            TMNFSectionHeader(title: "Session")

            Button {
                model.connect()
            } label: {
                Label("Connect", systemImage: "link")
            }
            .buttonStyle(.tmnfPrimaryFull)
            .disabled(!model.canConnect)
            .accessibilityIdentifier("steam.connectButton")

            Button {
                model.disconnect()
            } label: {
                Label("Disconnect", systemImage: "link.badge.minus")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(.tmnfSecondaryFull)
            .disabled(!model.canDisconnect)
            .accessibilityIdentifier("steam.disconnectButton")

            Button {
                model.forgetSavedSignIn()
            } label: {
                Label("Sign Out and Forget Saved Sign-In", systemImage: "trash")
                    .frame(maxWidth: .infinity)
            }
            .buttonStyle(.tmnfDestructiveFull)
            .accessibilityIdentifier("steam.forgetButton")

            Text("Forgets the saved Steam sign-in in this device's Keychain. The next launch asks for a Steam Guard code again.")
                .font(.footnote)
                .foregroundStyle(TMNFTheme.textTertiary)
        }
        .tmnfCard()
    }

    private var footer: some View {
        Text("The password and tokens are never shown in the log.")
            .font(.footnote)
            .foregroundStyle(TMNFTheme.textTertiary)
            .padding(.horizontal, 4)
    }

    private var fieldBackground: some View {
        RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
            .fill(TMNFTheme.surfaceStrong)
            .overlay(
                RoundedRectangle(cornerRadius: TMNFTheme.controlCorner, style: .continuous)
                    .stroke(TMNFTheme.stroke, lineWidth: 1)
            )
    }

    private var statusIcon: String {
        switch model.state {
        case .online, .playing: return "checkmark.circle.fill"
        case .failed: return "xmark.circle.fill"
        case .guardRequired: return "lock.shield"
        case .idle: return "circle.dashed"
        default: return "circle.lefthalf.filled"
        }
    }

    private var statusTint: Color {
        switch model.state {
        case .online, .playing: return TMNFTheme.success
        case .failed: return TMNFTheme.danger
        case .guardRequired: return TMNFTheme.warning
        default: return TMNFTheme.textSecondary
        }
    }
}
