# SoftStudio SDK One consumer ProGuard rules (v12.1, 2026-11-29).
# libsdkone.so calls back into Java BY NAME (JNI_OnLoad FindClass +
# GetMethodID). R8 must never rename or remove these classes, their
# constructors, or the callback methods. A renamed class aborts the
# process at launch: SIGABRT, ClassNotFoundException:
# com.softstudio.sdkone.internal.RawEvent (proven from a user's logcat,
# Samsung M35, 2026-11-29 13:40:12, 2 s after launch).
# Verified against the shipped libsdkone.so (arm64-v8a + armeabi-v7a,
# ON + OFF AARs — identical name list): every com/softstudio name in
# the .so is listed below. Nothing in this file may be removed without
# re-running the strings audit on libsdkone.so.
# JNI entry points (native methods, called from native code by name):
-keep class com.softstudio.sdkone.SoftStudio { *; }
-keep class com.softstudio.sdkone.internal.Native { *; }
# JNI callbacks (FindClass by name in JNI_OnLoad; <init> / onEvent /
# onStats are looked up with GetMethodID). These classes are referenced
# ONLY from native code — no Java class references them — so R8 treats
# them as dead code and renames/removes them without these rules:
-keep class com.softstudio.sdkone.internal.RawEvent { *; }
-keep class com.softstudio.sdkone.internal.RawStats { *; }
-keep class com.softstudio.sdkone.internal.EventSink { *; }
-keep class com.softstudio.sdkone.internal.MediaTapSink { *; }
# Types in native method signatures (L...; descriptors in libsdkone.so):
-keep class com.softstudio.sdkone.AecMode { *; }
-keep class com.softstudio.sdkone.DtmfMode { *; }
-keep class com.softstudio.sdkone.IceHandoverPolicy { *; }
-keep class com.softstudio.sdkone.IceTransportPolicy { *; }
-keep class com.softstudio.sdkone.JitterBufferType { *; }
-keep class com.softstudio.sdkone.LogLevel { *; }
-keep class com.softstudio.sdkone.MediaEncryption { *; }
-keep class com.softstudio.sdkone.MosMethod { *; }
-keep class com.softstudio.sdkone.OpusConfig { *; }
-keep class com.softstudio.sdkone.PushProvider { *; }
-keep class com.softstudio.sdkone.Transport { *; }
# Safety net: the whole SDK One package keeps its names, so a future
# native reference to another SDK One class can never break a release
# build the same way.
-keep class com.softstudio.sdkone.** { *; }
