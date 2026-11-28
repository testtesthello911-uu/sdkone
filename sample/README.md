# SoftStudio Sample app

Minimal demo of SoftStudio SDK One — and the proof that the whole thing
runs **without Firebase** (DESIGN.md row 4).

## What it proves

- **Zero Firebase:** no `google-services.json`, no Firebase SDK
  dependency, no FCM code — in this app or in the SDK it builds
  against.  Run `./gradlew :sample:dependencies` and grep for
  `firebase`: nothing.
- **Default = always-on:** the app starts the SDK from `MainActivity`
  and immediately starts the foreground service
  (`SdkOneAndroid.setAlwaysOn`), which holds the persistent SIP
  registration (TCP/TLS + 30 s keepalive probe).  The server can send
  an INVITE or a SIP MESSAGE at any time, even with the app closed.
  FCM (`SdkOnePush`) is a separate option for apps that want it — this
  sample never uses it.

## Run it

1. Open this directory in Android Studio (or Android IDE) and build
   `:sample:assembleDebug` — the sample builds against the library
   project in this tree, never a published AAR.
2. Install on a phone, enter the SIP account (URI, password, server),
   pick TLS or TCP, tap Register.
3. From a second device (or the server) call or message this account:
   the call rings, the message appears in the log — with no push
   service involved at all.

## Battery (read this — it is an Android limit, not an SDK one)

The always-on path needs the foreground service (started here) **and**
the phone's battery-optimization exemption for this app (Settings >
Apps > SoftStudio Sample > Battery > Unrestricted).  Without the
exemption, Doze can delay the held connection.  The app does not
request the exemption itself; the user grants it once in Settings.

## Audio routes — device checklist

The Audio route spinner lists `SdkOneAndroid.audioRoutes` (earpiece,
speaker, Bluetooth, wired headset) and re-renders on plug/unplug via
`SdkOneAndroid.addAudioRouteListener`.  The Settings section wires
`SdkOneSettings` (RNNoise toggle, STUN field, ICE toggle, "Apply best
settings").  Verify on a phone (`:sample:assembleDebug` builds it;
no host/JVM test can cover `AudioManager`):

1. Plug a Type-C headset in — the route appears in the spinner.
2. During a call, select Bluetooth — audio moves to the headset.
3. Unplug the headset mid-call — audio falls back (earpiece/speaker).
4. Toggle RNNoise off mid-call — the far end hears unfiltered mic audio;
   toggle it back on — denoising returns, with no audio gap.
5. Change the STUN server and place a new call — the new call gathers
   from the new server (check the log).
