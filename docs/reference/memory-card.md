# Memory card and saves

`vflash/save.h` stores named saves on the memory card. `vflash/card.h` is the
page-level driver under it. Both are part of every program built with
`vflash_add_program()`, and are dropped at link time when unused.

```c
#include <vflash/save.h>

vflash_save_write("my-game", &state, sizeof(state));
int32_t size = vflash_save_read("my-game", &state, sizeof(state));
```

See `examples/memory_card` for a complete program.

## Evidence

This comes from the source of V.Dream 2.0.0 and FlashEm, and from runs in both.
**It has not run on a console.** In particular, whether the BIOS leaves the SPI
master ready to use, and how long transfers take, are unknown: emulated
transfers finish at once.

| Item | As modeled by the emulators |
| --- | --- |
| Card | Atmel AT45DB642 DataFlash, 8 MB, 8192 pages of 1024 bytes, ID `1F 28` |
| SPI master | `0xA1000000`: start `+0x04`, done `+0x10` bit 0, data `+0x1C` and `+0x20`, up to 64 bits per command |
| Device select | GPIO A2 bit 3 (`0x90000094`): low for the card, high for the console's 64 KB settings flash |

The settings flash belongs to the BIOS, and the SDK never selects it. The chip
is sold with 1056-byte pages and can be switched once to 1024; a card still set
to 1056 is reported as `VFLASH_CARD_ERR_PAGES`. V.Dream maps the whole card at
`0xA0000000` but FlashEm maps only its first 64 KB, so the driver uses SPI
commands for everything.

## Layout

Retail games keep a file system at the start of the card (`VFLASH_EXT_FLAG` at
byte 0 and `0x4000`). Its format is not known here, so saves use only the last
2 MB: a marker page, then versions of saves. Each version is a header page
followed by its data. The first write to a card checks that the 2 MB are blank,
and fails with `VFLASH_SAVE_ERR_IN_USE` if they aren't. A retail game that fills
the card could still overwrite saves later; damaged ones are detected and skipped.

A write stores the data, reads it back, and only then writes the header. The
version before it is kept until the following write, and removed sooner if the
card is full. `tests/test_save.py` cuts the power at every page write and checks
that a complete version is always left.

Pages are rated for 100,000 writes. Save when the player asks or at checkpoints,
not every frame.
