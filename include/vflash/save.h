#ifndef VFLASH_SAVE_H
#define VFLASH_SAVE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//
// Named saves on the memory card.
//
// They live in the last 2 MB of the card, away from the file system retail
// games keep at its start. If that area already holds something else, writing
// fails with VFLASH_SAVE_ERR_IN_USE and the card is left alone.
//
// The previous version of a save is kept until the one after it is complete, so
// losing power while writing, or a damaged copy, falls back to the older one.
//
#define VFLASH_SAVE_NAME_MAX 31u                 // Longest name, without the NUL
#define VFLASH_SAVE_SIZE_MAX (1023u * 1024u)     // Largest save, in bytes

#define VFLASH_SAVE_OK             0
#define VFLASH_SAVE_ERR_NO_CARD   -1
#define VFLASH_SAVE_ERR_NOT_FOUND -2
#define VFLASH_SAVE_ERR_IN_USE    -3 // The save area holds data that isn't ours
#define VFLASH_SAVE_ERR_FULL      -4
#define VFLASH_SAVE_ERR_IO        -5
#define VFLASH_SAVE_ERR_ARGUMENT  -6 // Bad name or size, or the buffer is too small

//
// Find how large a buffer vflash_save_read() needs for a save. This is the size
// of its largest stored version.
//
// Returns the size in bytes, or a VFLASH_SAVE_ERR_* code.
//
int32_t vflash_save_size(const char *name);

//
// Read the newest undamaged version of a save.
//
// Returns the save's size in bytes, or a VFLASH_SAVE_ERR_* code. The buffer may
// hold partial data after an error.
//
int32_t vflash_save_read(const char *name, void *buf, uint32_t capacity);

//
// Write a new version of a save. The first write to a card also checks that the
// save area is unused, which reads all 2 MB of it.
//
// Returns VFLASH_SAVE_OK once the save has been read back correctly, or a
// VFLASH_SAVE_ERR_* code. The previous version survives a failed write.
//
int vflash_save_write(const char *name, const void *data, uint32_t size);

//
// Delete every version of a save.
//
int vflash_save_delete(const char *name);

#ifdef __cplusplus
}
#endif

#endif // VFLASH_SAVE_H
