/* pc_disc.h - GameCube disc image reader (CISO/ISO/GCM) */
#ifndef PC_DISC_H
#define PC_DISC_H

#include "types.h"

/* Initialize disc image reader. Searches for .ciso/.iso/.gcm in
 * current dir, orig/, rom/. Parses GCM filesystem into lookup table.
 * Returns 1 on success, 0 if no disc image found. */
int pc_disc_init(void);

/* Check if a disc image is open. */
int pc_disc_is_open(void);

/* After pc_disc_init: why it failed (PC_DISC_*), and the open disc's 6-character game ID
 * plus revision byte (id[0] == 0 if none). */
#define PC_DISC_OK        0
#define PC_DISC_NOT_FOUND 1  /* no .iso/.gcm/.ciso file */
#define PC_DISC_INVALID   2  /* a file, but not a GameCube disc image */
int pc_disc_status(void);
void pc_disc_game_id(char id[7], int* revision);

/* Find a file in the disc FST by path (e.g., "COPYDATE", "audiores/banks/bank0.aw").
 * Leading '/' is stripped automatically. Returns 1 if found. */
int pc_disc_find_file(const char* path, u32* disc_offset, u32* file_size);

/* Read bytes from a logical disc offset. Returns 1 on success. */
int pc_disc_read(u32 offset, void* dest, u32 size);

/* Extract DOL and REL as malloc'd buffers (for pc_assets.c). */
u8* pc_disc_extract_dol(void);
u8* pc_disc_extract_rel(void); /* handles Yaz0 decompression */

/* Close disc image and free resources. */
void pc_disc_shutdown(void);

#endif /* PC_DISC_H */
