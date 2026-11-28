# SoftStudio SDK One consumer ProGuard rules: keep the JNI entry points
# (they are called from native code by name).
-keep class com.softstudio.sdkone.SoftStudio { *; }
-keep class com.softstudio.sdkone.internal.Native { *; }
