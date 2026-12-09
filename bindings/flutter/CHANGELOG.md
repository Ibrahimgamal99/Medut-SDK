# Changelog

## 2.2.0 — 2026-12-09

Added:

- iOS: `MedutCallKit.updateCallerName(_:name:)` in MedutKit, the plugin's
  Swift SDK, shows the app's own name for a call in the system call UI.
  `CallKitOptions.unknownCallerName` replaces "Incoming call" for a push
  that names no caller.

Fixed:

- `SdpNegotiationEvent.localSdp` and `remoteSdp` carry the SDP; they have
  been empty since 2.0.0.
- An incoming offer refused for "no common media" says why in the call's
  `CallStateEvent` reason. Before, every such refusal read "...the peer
  requires encrypted media". See
  [docs/CHANGELOG.md](../../docs/CHANGELOG.md).

## 2.1.0 — 2026-12-08

Added:

- `Account.call(uri, headers:)`: headers on this call's INVITE only, after
  the account's own, for a per-call hint such as the caller ID the user
  picked. It works on every platform: over Pigeon to the Kotlin and Swift
  SDKs on Android and iOS, and to `medut_call_invite_with_headers` over
  dart:ffi on desktop. A name that is not a SIP token, a value with a line
  break, or more than 16 headers fails with `invalidArgument`.
- `MedutConfig.opusApplication` (`OpusApplication.voip` default, `audio`,
  `restrictedLowDelay`) and `MedutConfig.audioPtimeMs` (10, 20, 40 or 60).
- The example app has a Tuning tab for the media settings.

Changed:

- Opus now encodes in VOIP mode by default (it was AUDIO); see
  [docs/CHANGELOG.md](../../docs/CHANGELOG.md).
- An outgoing call's `CallStateEvent` for `CallState.ringing` carries
  `"180 Ringing"` or `"183 Session Progress"` in its reason.
- The example app builds with Gradle 9.5.0, AGP 9.3.1 and Kotlin 2.4.20.

Fixed:

- iOS: accounts restored from the Keychain no longer force TLS verification
  (`verifyTLSOverride`).

## 2.0.0 — 2026-11-05

The native libraries underneath the plugin (the Kotlin SDK's `libmedut.so`,
`Medut.xcframework` on iOS and the desktop library reached over `dart:ffi`)
now run Medut's own SIP and media stack on libre instead of baresip. The Dart
API is unchanged; the call and registration behaviour changes that come with
the new stack are listed in [docs/CHANGELOG.md](../../docs/CHANGELOG.md)
under 2.0.0.

Added:

- `MedutConfig.logLevel` below 0 now turns log events off on Android and
  iOS as well as on desktop. The native SDKs gained `LogLevel.OFF` (-1), so
  the plugin sends any negative value as -1 instead of raising it to 0.
- `Account.refreshRegistration()`: re-send the REGISTER in place (same
  Call-ID and Contact), as a push wake-up does.
- `Account.setReliableProvisional(ReliableProvisionalMode)` for 100rel/PRACK.
- `Medut.pushWake(data)` and `Medut.pushNewToken(token)`, static, for apps on
  `firebase_messaging`: Android runs `MedutPush.wake` on a background thread;
  iOS `pushWake` throws `UNSUPPORTED` (PushKit must reach the SDK natively).
- `Medut.strerror(code)`, `MedutConfig.copyWith`, and
  `SdpNegotiationEvent.rejectedCodecs` / `warnings`.
- Log and registrar-warning events, which belong to no account, also reach
  every `Account.events`.
- Concurrent `Medut.start()` calls share one instance.
- The example app runs on desktop too (no Telecom, CallKit or runtime
  permissions there).
- **Desktop (Linux, macOS, Windows) over `dart:ffi`.** `lib/src/ffi_backend.dart`
  implements the plugin's host API on the C library, so the same Dart API runs
  on desktop. `Medut.start(libPath:)` loads the library from a given path;
  mobile-only features (Telecom/CallKit, remembered accounts, audio routes)
  do nothing there. Tested by `test/medut_smoke_test.dart` against the
  shipped core (skipped when it is not there).
- **The plugin ships the Linux and Windows cores, for x64 and arm64.**
  `linux/<arch>/medut.so` and `windows/<arch>/medut.dll` are committed and
  declared as FFI plugins, so Flutter bundles the one for the app's target
  and `Medut.start()` needs no `libPath` there. The Linux ones are built on
  CentOS 7 with OpenSSL linked in, so they run on glibc 2.17+ distros. The
  manual `desktop-libs.yml` workflow builds, tests and (with `commit=true`)
  commits all four.

Fixed:

- The audio routes stream keeps working after `shutdown()` then `start()`.
- An event that lacks its call (or its stats) arrives as `UnknownEvent`
  instead of failing a null check and stopping the event stream.
- `AudioSessionMode` crosses as explicit raw values (0, 1, 2), not enum
  positions.
- `logLevel` above 3 is clamped instead of refused by the native side.
- `Medut.start()` on a running SDK warns in debug builds when the config or
  options differ from the running ones (they are still ignored).
- `Account.destroy()` twice is a no-op; the call finalizer stays quiet after
  `detach()` / `shutdown()`.

The plugin is now a Pigeon layer over the native SDKs (Kotlin on Android,
MedutKit on iOS), which own the stack for the process lifetime.  Breaking:

- **Desktop goes through `dart:ffi`.** On Linux, macOS and Windows the same
  Dart API drives the C library directly (see Added above).
- **Async.** Actions return `Future`s and throw `MedutException`;
  `createAccount`, `Account.call`, `Call.info`, `Call.getStats`,
  `Call.isHeld` / `isMuted` / `iceState` included.
- **Config defaults.** `MedutConfig` fields are nullable, and null keeps the
  C default (the old `0` / `-1` sentinels are gone).  New fields for session
  timers, MOS method and handover tuning.
- **Start options.** `Medut.start(audioSession:, monitorNetwork:)` replaces
  `manageAudioSession` / `libPath` / `reattachIfRunning`; `reattached` now
  means the native side had already started the stack.
- **Accounts and calls are handles by id.** `Account.regState` and
  `Call.state` are cached from events (`Account.refreshRegState()` reads it
  now).  An ended `Call` stays usable for as long as it is held.
- **App-owned audio** lives in the native SDKs; `appOwnedAudioActive()` and
  `appOwnedAudioFormat()` are async.
- **Telecom and CallKit.** `Medut.start(telecom: true)` registers every
  call with the system: the Kotlin SDK's self-managed ConnectionService on
  Android, MedutKit's CallKit provider on iOS. System call UI, no fight with
  cellular calls, and incoming calls that ring with no Flutter engine up.
- **Built-in Kotlin.** The Android plugin no longer applies the Kotlin
  Gradle Plugin itself. Minimum Flutter 3.44 / Dart 3.12.
- **Remembered accounts.** `createAccount(remember: true)` hands the config
  to the native account store (Keystore-encrypted file on Android, Keychain
  on iOS); a process started at launch or by a push registers it before any
  Dart runs, and `Medut.start()` then attaches and finds it in `accounts`.
  `Account.destroy(forget: true)`, `forgetAccount()` and
  `rememberedAccounts()` manage the store.
- **`CallStateEvent.endedLocally`**: this side ended the call, including a
  Decline from the system call UI, a Bluetooth headset or a watch, so call
  history can tell a declined call from a missed one.

## 1.0.0

Initial release of the Flutter plugin for Medut: accounts, calls, transfer,
messaging, presence, ICE server configuration, network handover, audio routing,
app-owned audio on Android and iOS, and media statistics, over `dart:ffi` with
bundled native libraries for Android and iOS.
