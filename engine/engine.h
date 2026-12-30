// Plays files with libmpv and draws them into a window's shared video textures from its own thread.
// Every call belongs to the UI thread, and none waits for the player except open and close.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Answers 0 on failure; bleedeo_engine_last_error then says why.
uint64_t bleedeo_engine_open(uint64_t host, uint32_t slot);
// Copies as much of the message as fits, without a terminator, and answers its full length.
int32_t bleedeo_engine_last_error(uint8_t *buf, size_t cap);
// Queues an mpv command, written as a JSON array of strings, numbers and booleans. Answers 0, or a
// negative mpv error if it is malformed. A command that fails later is reported as an event.
int32_t bleedeo_engine_command(uint64_t e, const uint8_t *json, size_t len);
// Queues a change to an mpv property. Answers like bleedeo_engine_command.
int32_t bleedeo_engine_set(uint64_t e, const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len);
// Copies one event and answers its length, or 0 when there is none. An event that does not fit stays
// queued, and the answer is its length made negative. Events are JSON objects in the format of mpv's
// IPC protocol, with two differences: the "data" of a property-change is always a string, and a failed
// end-file also has the "path". Two events are ours: "command-failed" with "error", and "fatal" with
// "error" when drawing cannot go on.
int32_t bleedeo_engine_next_event(uint64_t e, uint8_t *buf, size_t cap);
// Readable when there may be events, but at most ten times a second. bleedeo_engine_next_event resets
// it, so call that until it answers 0.
int32_t bleedeo_engine_event_fd(uint64_t e);
// Matches the picture to the window's size. Does nothing if that has not changed.
void bleedeo_engine_resize(uint64_t e);
// Stops playback and frees everything. Call it before closing the window.
void bleedeo_engine_close(uint64_t e);
