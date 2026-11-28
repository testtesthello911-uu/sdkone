/* @file softstudio_jni.h
 *
 * SoftStudio JNI extensions — the part of the JNI layer that SdkOne's own
 * bindings do not have: the v6.4 hangup watcher, the video push/display
 * bridge, the audio conference, and the additive-voice runtime toggle.
 *
 * Implemented in softstudio_jni.c.  The two functions declared here are
 * called from medut_jni.c's on_event() (the single SdkOne event dispatch):
 * ss_jni_on_event() drives the watcher (no JNI needed — it only calls
 * medut_*), ss_jni_forward_to_java() forwards events to the Java
 * SoftStudioListener (needs the JNIEnv of the event thread).
 *
 * The Java side is com.softstudio.sdkone.SoftStudio (static
 * natives) + SoftStudioListener + VideoFrameListener.
 */
#ifndef SOFTSTUDIO_JNI_H
#define SOFTSTUDIO_JNI_H

#include <jni.h>

#include "medut.h"

/* Drive the hangup watcher from one SdkOne event.  Called from
 * medut_jni.c's on_event() before the Kotlin EventSink call; runs on
 * SdkOne's event dispatch thread.  Cheap: a mutex + (at most) one
 * watch create/destroy per call-state change. */
void ss_jni_on_event(const medut_event_t *ev);

/* Forward one SdkOne event to the Java SoftStudioListener, if one is
 * registered.  Called from medut_jni.c's on_event() with the event
 * thread's JNIEnv. */
void ss_jni_forward_to_java(JNIEnv *env, const medut_event_t *ev);

/* Stop the watcher poll thread.  Called from SoftStudio.shutdown(). */
void ss_jni_shutdown(void);

#endif
