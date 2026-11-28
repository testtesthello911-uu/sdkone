package com.softstudio.sdkone

/**
 * Decoded remote video frames.  One packed I420 frame per call:
 * Y (w*h) then U (w/2 * h/2) then V (w/2 * h/2), no stride padding.
 *
 * Runs on the RTP receive thread — copy the bytes if they are kept,
 * and post to the UI thread before drawing.
 */
interface VideoFrameListener {
    fun onVideoFrame(call: Long, i420: ByteArray, width: Int, height: Int, tsUs: Long)
}
