#include "vflash/card.h"

#define REG(address) (*(volatile uint32_t *)(address))

// GPIO A2 bit 3 picks the SPI device: low is the memory card, high is the
// console's own settings flash, which must never be written.
#define GPIO_A2_DIR   REG(0x90000090)
#define GPIO_A2_OUT   REG(0x90000094)
#define CARD_SELECT_N (1u << 3)

#define SPI_START     REG(0xA1000004)
#define SPI_STATUS    REG(0xA1000010)
#define SPI_DATA_HIGH REG(0xA100001C)
#define SPI_DATA_LOW  REG(0xA1000020)
#define SPI_DONE      1u

#define CMD_READ          0x03u
#define CMD_ERASE_PAGE    0x81u
#define CMD_BUFFER_COMMIT 0x83u // Buffer 1 to a page, erasing it first
#define CMD_BUFFER_WRITE  0x84u
#define CMD_READ_ID       0x9Fu
#define CMD_READ_STATUS   0xD7u

#define STATUS_READY      0x80u
#define STATUS_1024_PAGES 0x01u

#define SPI_TIMEOUT  1000000u
#define BUSY_TIMEOUT 1000000u

// Run one command of up to 64 bits, sent from the top of high. The reply's last
// 32 bits (or all of a shorter one) come back in *reply.
static int transfer(uint32_t high, uint32_t low, uint32_t bits, uint32_t *reply)
{
    GPIO_A2_OUT &= ~CARD_SELECT_N;
    GPIO_A2_DIR |= CARD_SELECT_N;
    SPI_DATA_HIGH = high;
    SPI_DATA_LOW = low;
    SPI_START = (bits - 1u) << 16 | 1u;
    uint32_t timeout = SPI_TIMEOUT;
    while ((SPI_STATUS & SPI_DONE) == 0) {
        if (--timeout == 0) return VFLASH_CARD_ERR_IO;
    }
    *reply = bits > 32u ? SPI_DATA_LOW : SPI_DATA_HIGH;
    return VFLASH_CARD_OK;
}

static int wait_ready(uint32_t *status)
{
    for (uint32_t i = 0; i < BUSY_TIMEOUT; ++i) {
        if (transfer(CMD_READ_STATUS << 24, 0, 16, status) != VFLASH_CARD_OK) break;
        if (*status & STATUS_READY) return VFLASH_CARD_OK;
    }
    return VFLASH_CARD_ERR_IO;
}

int vflash_card_probe(void)
{
    uint32_t id, status;
    if (transfer(CMD_READ_ID << 24, 0, 32, &id) != VFLASH_CARD_OK ||
        (id & 0x00FFFF00u) != 0x001F2800u ||
        wait_ready(&status) != VFLASH_CARD_OK) {
        return VFLASH_CARD_ERR_MISSING;
    }
    return (status & STATUS_1024_PAGES) ? VFLASH_CARD_OK : VFLASH_CARD_ERR_PAGES;
}

int vflash_card_read(uint32_t offset, void *buf, uint32_t size)
{
    uint8_t *out = (uint8_t *)buf;
    uint32_t word;
    if (offset > VFLASH_CARD_SIZE || size > VFLASH_CARD_SIZE - offset || (!buf && size)) {
        return VFLASH_CARD_ERR_IO;
    }
    if (wait_ready(&word) != VFLASH_CARD_OK) return VFLASH_CARD_ERR_IO;
    for (uint32_t done = 0; done < size; done += 4u) {
        if (transfer(CMD_READ << 24 | (offset + done), 0, 64, &word) != VFLASH_CARD_OK) {
            return VFLASH_CARD_ERR_IO;
        }
        for (uint32_t i = 0; i < 4u && done + i < size; ++i) {
            out[done + i] = (uint8_t)(word >> (24u - 8u * i));
        }
    }
    return VFLASH_CARD_OK;
}

int vflash_card_write_page(uint32_t page, const void *data, uint32_t size)
{
    const uint8_t *in = (const uint8_t *)data;
    uint32_t reply;
    if (page >= VFLASH_CARD_PAGE_COUNT || size > VFLASH_CARD_PAGE_SIZE || (!data && size) ||
        wait_ready(&reply) != VFLASH_CARD_OK) {
        return VFLASH_CARD_ERR_IO;
    }
    for (uint32_t offset = 0; offset < VFLASH_CARD_PAGE_SIZE; offset += 4u) {
        uint32_t word = 0;
        for (uint32_t i = 0; i < 4u; ++i) {
            word = word << 8 | (offset + i < size ? in[offset + i] : 0xFFu);
        }
        if (transfer(CMD_BUFFER_WRITE << 24 | offset, word, 64, &reply) != VFLASH_CARD_OK) {
            return VFLASH_CARD_ERR_IO;
        }
    }
    if (transfer(CMD_BUFFER_COMMIT << 24 | page << 10, 0, 32, &reply) != VFLASH_CARD_OK) {
        return VFLASH_CARD_ERR_IO;
    }
    return wait_ready(&reply);
}

int vflash_card_erase_page(uint32_t page)
{
    uint32_t reply;
    if (page >= VFLASH_CARD_PAGE_COUNT || wait_ready(&reply) != VFLASH_CARD_OK ||
        transfer(CMD_ERASE_PAGE << 24 | page << 10, 0, 32, &reply) != VFLASH_CARD_OK) {
        return VFLASH_CARD_ERR_IO;
    }
    return wait_ready(&reply);
}
