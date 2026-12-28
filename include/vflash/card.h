#ifndef VFLASH_CARD_H
#define VFLASH_CARD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//
// Raw access to the 8 MB memory card (Atmel AT45DB642 DataFlash on the SPI
// master). Retail games keep their own file system on the card, so programs
// should store data through vflash/save.h, which stays out of its way.
//
#define VFLASH_CARD_PAGE_SIZE  1024u
#define VFLASH_CARD_PAGE_COUNT 8192u
#define VFLASH_CARD_SIZE       (VFLASH_CARD_PAGE_COUNT * VFLASH_CARD_PAGE_SIZE)

#define VFLASH_CARD_OK            0
#define VFLASH_CARD_ERR_MISSING  -1 // No card, or not a card we know
#define VFLASH_CARD_ERR_PAGES    -2 // The card is set to 1056-byte pages
#define VFLASH_CARD_ERR_IO       -3 // Bad argument, or the card stopped answering

//
// Look for a card. Call before each group of accesses, since the player can
// swap cards at any time.
//
// Returns VFLASH_CARD_OK, or a VFLASH_CARD_ERR_* code.
//
int vflash_card_probe(void);

//
// Read size bytes starting at a byte offset on the card.
//
int vflash_card_read(uint32_t offset, void *buf, uint32_t size);

//
// Erase one page and write size bytes (at most VFLASH_CARD_PAGE_SIZE) to it.
// The rest of the page becomes 0xFF. Each page is rated for 100,000 writes.
//
int vflash_card_write_page(uint32_t page, const void *data, uint32_t size);

//
// Erase one page to 0xFF.
//
int vflash_card_erase_page(uint32_t page);

#ifdef __cplusplus
}
#endif

#endif // VFLASH_CARD_H
