import SwiftUI

/// Sheet for signing in to a separate Steam account for "playing" presence.
///
/// The password is entered in a `SecureField`, kept out of all logs, and is
/// saved to the Keychain only when the user enables Remember password (off by
/// default).
struct SteamSignInSheet: View {
    @ObservedObject var model: SteamSignInModel
    @Environment(\.dismiss) private var dismiss
    @FocusState private var guardFocused: Bool

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    TextField("Account name", text: $model.accountName)
                        .textContentType(.username)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                        .keyboardType(.asciiCapable)
                        .submitLabel(.next)
                        .disabled(model.fieldsDisabled)
                        .accessibilityIdentifier("steam.accountField")

                    SecureField("Password", text: $model.password)
                        .textContentType(.password)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled(true)
                        .submitLabel(.go)
                        .disabled(model.fieldsDisabled)
                        .accessibilityIdentifier("steam.passwordField")
                        .onSubmit {
                            model.connect()
                        }

                    Toggle("Remember password", isOn: $model.rememberPassword)
                        .disabled(model.fieldsDisabled)
                        .accessibilityIdentifier("steam.rememberToggle")
                } header: {
                    Text("Account")
                } footer: {
                    Text("Use a separate Steam account, not your main one. When off, the password stays in memory only. When on, it is saved in this device's Keychain.")
                }

                if model.isGuardRequired {
                    Section {
                        Text("Enter the Steam Guard code from your email or Steam mobile app.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)

                        TextField("Steam Guard code", text: $model.guardCode)
                            .textContentType(.oneTimeCode)
                            .textInputAutocapitalization(.characters)
                            .autocorrectionDisabled(true)
                            .keyboardType(.asciiCapable)
                            .submitLabel(.send)
                            .focused($guardFocused)
                            .accessibilityIdentifier("steam.guardCodeField")
                            .onSubmit {
                                model.submitGuardCode()
                            }

                        Button("Submit") {
                            model.submitGuardCode()
                        }
                        .disabled(!model.canSubmitGuardCode)
                        .accessibilityIdentifier("steam.submitGuardButton")
                    } header: {
                        Text("Steam Guard")
                    }
                }

                Section {
                    HStack(spacing: 12) {
                        Button("Connect") {
                            model.connect()
                        }
                        .buttonStyle(.borderedProminent)
                        .disabled(!model.canConnect)
                        .accessibilityIdentifier("steam.connectButton")

                        Spacer()

                        Button("Disconnect", role: .destructive) {
                            model.disconnect()
                        }
                        .buttonStyle(.bordered)
                        .disabled(!model.canDisconnect)
                        .accessibilityIdentifier("steam.disconnectButton")
                    }

                    Button("Sign Out and Forget Saved Sign-In", role: .destructive) {
                        model.forgetSavedSignIn()
                    }
                    .accessibilityIdentifier("steam.forgetButton")
                } footer: {
                    Text("Forgets the saved Steam sign-in in this device's Keychain. The next launch asks for a Steam Guard code again.")
                }

                Section("Status") {
                    HStack(spacing: 8) {
                        if model.isConnecting {
                            ProgressView()
                        }
                        Text(model.statusText.isEmpty ? "Steam presence: idle" : model.statusText)
                            .font(.footnote.monospaced())
                            .foregroundStyle(model.state == .failed ? Color.red : Color.primary)
                            .textSelection(.enabled)
                            .accessibilityIdentifier("steam.statusText")
                    }
                }
            }
            .navigationTitle("Steam")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") {
                        dismiss()
                    }
                }
            }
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
}
