// Counts how often it has been started, and keeps the count on the memory card.
#include <vflash/draw.h>
#include <vflash/save.h>
#include <vflash/video.h>
#if VFLASH_ENABLE_MMU
#include <vflash/mmu.h>
#endif

#define SAVE_NAME "sdk-boot-counter"

volatile uint32_t boot_marker;
volatile uint32_t startup_status;
volatile uint32_t data_cookie = 0x13579BDFu;
volatile uint32_t card_boots;       // The count this start wrote
volatile int32_t card_read_status;  // Size read, or a VFLASH_SAVE_ERR_* code
volatile int32_t card_write_status = 1;

static void format_number(char *out, uint32_t value)
{
    char digits[10];
    int count = 0;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (count) *out++ = digits[--count];
    *out = '\0';
}

void vflash_main(void)
{
    startup_status = (boot_marker == 0 && data_cookie == 0x13579BDFu) ? 0x600D600Du : 0xBAD00001u;
    boot_marker = 0x56464C53u;
#if VFLASH_ENABLE_MMU
    if (vflash_mmu_init() == VFLASH_MMU_OK && vflash_mmu_identity() == VFLASH_MMU_OK) vflash_mmu_enable();
#endif

    uint32_t boots = 0;
    card_read_status = vflash_save_read(SAVE_NAME, &boots, sizeof(boots));
    if (card_read_status != (int32_t)sizeof(boots)) boots = 0;
    ++boots;
    card_boots = boots;
    card_write_status = vflash_save_write(SAVE_NAME, &boots, sizeof(boots));

    vflash_framebuffer_t fb;
    if (vflash_video_init(&fb)) {
        char number[11];
        format_number(number, boots);
        draw_clear(&fb, 0x101820);
        draw_text(&fb, 24, 80, "Times started:", 0xFFFFFF, 2);
        draw_text(&fb, 24, 104, number, 0x80E0A0, 2);
        draw_text(&fb, 24, 136, card_write_status == VFLASH_SAVE_OK ? "Saved to the memory card" : "Could not save to the memory card",
                  0xFFFFFF, 1);
        vflash_video_present(&fb);
    }
    for (;;) {
    }
}
