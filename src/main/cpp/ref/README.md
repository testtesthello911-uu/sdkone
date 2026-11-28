# Reference only — NOT compiled, NOT shipped in the AAR

These files are the BareSip v3 donor sources kept for reference while
porting (the watcher state machine, the RNNoise filter, the video
path).  The code that actually ships is the SoftStudio port:
`ss_watch.{c,h}` (the watcher), `medut/src/audio/ss_rnnoise.{c,h}`
(RNNoise), `medut/src/media/ss_video.c` (video).  Nothing in this
directory is on any CMakeLists source list.

License: the donor files are BSD-3-Clause (BareSip); the notice is
kept in the source files themselves and in the module NOTICE file.
