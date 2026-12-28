#include "vflash/save.h"
#include "vflash/card.h"

// The save area is a marker page followed by versions of saves. A version is a
// header page and then its data pages. Its header is written last and erased to
// delete it, so a version exists only while a valid header does.
#define AREA_PAGES 2048u
#define AREA_FIRST (VFLASH_CARD_PAGE_COUNT - AREA_PAGES)
#define AREA_END   VFLASH_CARD_PAGE_COUNT

#define MARKER_MAGIC 0x41535656u // "VVSA"
#define HEADER_MAGIC 0x31535656u // "VVS1"

typedef struct save_header {
    uint32_t magic;
    uint32_t sequence; // Higher is newer
    uint32_t size;
    uint32_t data_crc;
    char name[VFLASH_SAVE_NAME_MAX + 1u];
    uint32_t header_crc; // Of everything above
} save_header_t;

typedef struct save_entry {
    uint32_t page; // Header page, 0 if there is no entry
    save_header_t header;
} save_entry_t;

static uint32_t crc32(uint32_t crc, const void *data, uint32_t size)
{
    const uint8_t *bytes = (const uint8_t *)data;
    crc = ~crc;
    for (uint32_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static uint32_t data_pages(uint32_t size)
{
    return (size + VFLASH_CARD_PAGE_SIZE - 1u) / VFLASH_CARD_PAGE_SIZE;
}

static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int copy_name(char *out, const char *name)
{
    uint32_t length = 0;
    if (!name) return VFLASH_SAVE_ERR_ARGUMENT;
    while (name[length]) {
        if (length == VFLASH_SAVE_NAME_MAX) return VFLASH_SAVE_ERR_ARGUMENT;
        ++length;
    }
    if (length == 0) return VFLASH_SAVE_ERR_ARGUMENT;
    for (uint32_t i = 0; i <= VFLASH_SAVE_NAME_MAX; ++i) out[i] = i < length ? name[i] : '\0';
    return VFLASH_SAVE_OK;
}

// Returns 1 if the area is ours, 0 if it isn't, or an error.
static int area_is_ours(void)
{
    uint32_t magic;
    if (vflash_card_probe() != VFLASH_CARD_OK) return VFLASH_SAVE_ERR_NO_CARD;
    if (vflash_card_read(AREA_FIRST * VFLASH_CARD_PAGE_SIZE, &magic, sizeof(magic)) != VFLASH_CARD_OK) {
        return VFLASH_SAVE_ERR_IO;
    }
    return magic == MARKER_MAGIC;
}

static int claim_area(void)
{
    static const uint32_t marker = MARKER_MAGIC;
    uint32_t words[64];
    int ours = area_is_ours();
    if (ours != 0) return ours < 0 ? ours : VFLASH_SAVE_OK;
    for (uint32_t at = AREA_FIRST * VFLASH_CARD_PAGE_SIZE; at < VFLASH_CARD_SIZE; at += sizeof(words)) {
        if (vflash_card_read(at, words, sizeof(words)) != VFLASH_CARD_OK) return VFLASH_SAVE_ERR_IO;
        for (uint32_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
            if (words[i] != 0xFFFFFFFFu) return VFLASH_SAVE_ERR_IN_USE;
        }
    }
    return vflash_card_write_page(AREA_FIRST, &marker, sizeof(marker)) == VFLASH_CARD_OK
        ? VFLASH_SAVE_OK : VFLASH_SAVE_ERR_IO;
}

// Find the first entry at or after page. Returns 1 if found, 0 at the end, or an error.
static int next_entry(uint32_t page, save_entry_t *entry)
{
    save_header_t *header = &entry->header;
    for (; page < AREA_END; ++page) {
        uint32_t at = page * VFLASH_CARD_PAGE_SIZE;
        if (vflash_card_read(at, &header->magic, sizeof(header->magic)) != VFLASH_CARD_OK) {
            return VFLASH_SAVE_ERR_IO;
        }
        if (header->magic != HEADER_MAGIC) continue;
        if (vflash_card_read(at, header, sizeof(*header)) != VFLASH_CARD_OK) return VFLASH_SAVE_ERR_IO;
        if (header->header_crc != crc32(0, header, sizeof(*header) - sizeof(header->header_crc)) ||
            header->size > VFLASH_SAVE_SIZE_MAX || data_pages(header->size) >= AREA_END - page) {
            continue;
        }
        entry->page = page;
        return 1;
    }
    return 0;
}

static uint32_t entry_end(const save_entry_t *entry)
{
    return entry->page + 1u + data_pages(entry->header.size);
}

// Find the newest version of a save that is older than *before, or the newest
// of all if before is null. Returns 1 if found, 0 if not, or an error.
static int find_version(const char *name, const save_entry_t *before, save_entry_t *found)
{
    save_entry_t entry;
    uint32_t page = AREA_FIRST + 1u;
    int result;
    found->page = 0;
    while ((result = next_entry(page, &entry)) > 0) {
        page = entry_end(&entry);
        if (!same_name(entry.header.name, name)) continue;
        if (before && entry.header.sequence >= before->header.sequence) continue;
        if (found->page == 0 || entry.header.sequence > found->header.sequence) *found = entry;
    }
    return result < 0 ? result : found->page != 0;
}

// Returns 1 if the entry's data is undamaged, 0 if it isn't, or an error.
static int is_intact(const save_entry_t *entry)
{
    uint8_t chunk[256];
    uint32_t crc = 0;
    uint32_t at = (entry->page + 1u) * VFLASH_CARD_PAGE_SIZE;
    for (uint32_t left = entry->header.size; left > 0;) {
        uint32_t size = left < sizeof(chunk) ? left : sizeof(chunk);
        if (vflash_card_read(at, chunk, size) != VFLASH_CARD_OK) return VFLASH_SAVE_ERR_IO;
        crc = crc32(crc, chunk, size);
        at += size;
        left -= size;
    }
    return crc == entry->header.data_crc;
}

static int delete_entry(const save_entry_t *entry)
{
    return vflash_card_erase_page(entry->page) == VFLASH_CARD_OK ? VFLASH_SAVE_OK : VFLASH_SAVE_ERR_IO;
}

// Keep only the newest undamaged version of a save, returned in *kept (page 0
// if there is none). *sequence becomes one that is newer than all of them.
static int prune(const char *name, save_entry_t *kept, uint32_t *sequence)
{
    save_entry_t entry, previous;
    int result = find_version(name, 0, &entry);
    kept->page = 0;
    *sequence = result > 0 ? entry.header.sequence + 1u : 1u;
    while (result > 0) {
        int intact = kept->page ? 0 : is_intact(&entry);
        if (intact < 0) return intact;
        if (intact) {
            *kept = entry;
        } else {
            int status = delete_entry(&entry);
            if (status != VFLASH_SAVE_OK) return status;
        }
        previous = entry;
        result = find_version(name, &previous, &entry);
    }
    return result;
}

// Find room for count pages in a row. Returns the first, 0 if there is no room, or an error.
static int32_t find_room(uint32_t count)
{
    save_entry_t entry;
    uint32_t start = AREA_FIRST + 1u;
    int result;
    while ((result = next_entry(start, &entry)) > 0) {
        if (entry.page - start >= count) return (int32_t)start;
        start = entry_end(&entry);
    }
    if (result < 0) return result;
    return AREA_END - start >= count ? (int32_t)start : 0;
}

// Drop the older versions of every save, to make room.
static int prune_all(void)
{
    save_entry_t entry, kept;
    uint32_t page = AREA_FIRST + 1u, sequence;
    int result;
    while ((result = next_entry(page, &entry)) > 0) {
        page = entry_end(&entry);
        result = prune(entry.header.name, &kept, &sequence);
        if (result < 0) return result;
    }
    return result;
}

int32_t vflash_save_size(const char *name)
{
    char key[VFLASH_SAVE_NAME_MAX + 1u];
    save_entry_t entry, previous;
    int32_t largest = VFLASH_SAVE_ERR_NOT_FOUND;
    int result = copy_name(key, name);
    if (result != VFLASH_SAVE_OK) return result;
    result = area_is_ours();
    if (result <= 0) return result < 0 ? result : VFLASH_SAVE_ERR_NOT_FOUND;
    result = find_version(key, 0, &entry);
    while (result > 0) {
        if ((int32_t)entry.header.size > largest) largest = (int32_t)entry.header.size;
        previous = entry;
        result = find_version(key, &previous, &entry);
    }
    return result < 0 ? result : largest;
}

int32_t vflash_save_read(const char *name, void *buf, uint32_t capacity)
{
    char key[VFLASH_SAVE_NAME_MAX + 1u];
    save_entry_t entry, previous;
    int result = copy_name(key, name);
    if (result != VFLASH_SAVE_OK) return result;
    if (!buf && capacity) return VFLASH_SAVE_ERR_ARGUMENT;
    result = area_is_ours();
    if (result <= 0) return result < 0 ? result : VFLASH_SAVE_ERR_NOT_FOUND;
    result = find_version(key, 0, &entry);
    while (result > 0) {
        if (entry.header.size > capacity) return VFLASH_SAVE_ERR_ARGUMENT;
        if (vflash_card_read((entry.page + 1u) * VFLASH_CARD_PAGE_SIZE, buf, entry.header.size) != VFLASH_CARD_OK) {
            return VFLASH_SAVE_ERR_IO;
        }
        if (crc32(0, buf, entry.header.size) == entry.header.data_crc) return (int32_t)entry.header.size;
        previous = entry;
        result = find_version(key, &previous, &entry);
    }
    return result < 0 ? result : VFLASH_SAVE_ERR_NOT_FOUND;
}

int vflash_save_write(const char *name, const void *data, uint32_t size)
{
    save_entry_t entry, kept;
    save_header_t *header = &entry.header;
    const uint8_t *bytes = (const uint8_t *)data;
    int result = copy_name(header->name, name);
    if (result != VFLASH_SAVE_OK) return result;
    if (size > VFLASH_SAVE_SIZE_MAX || (!data && size)) return VFLASH_SAVE_ERR_ARGUMENT;
    result = claim_area();
    if (result != VFLASH_SAVE_OK) return result;
    result = prune(header->name, &kept, &header->sequence);
    if (result < 0) return result;

    int32_t room = find_room(1u + data_pages(size));
    if (room == 0) {
        result = prune_all();
        if (result < 0) return result;
        room = find_room(1u + data_pages(size));
    }
    if (room <= 0) return room < 0 ? room : VFLASH_SAVE_ERR_FULL;

    entry.page = (uint32_t)room;
    header->magic = HEADER_MAGIC;
    header->size = size;
    header->data_crc = crc32(0, data, size);
    header->header_crc = crc32(0, header, sizeof(*header) - sizeof(header->header_crc));
    for (uint32_t done = 0; done < size; done += VFLASH_CARD_PAGE_SIZE) {
        uint32_t left = size - done;
        if (vflash_card_write_page(entry.page + 1u + done / VFLASH_CARD_PAGE_SIZE, bytes + done,
                                   left < VFLASH_CARD_PAGE_SIZE ? left : VFLASH_CARD_PAGE_SIZE) != VFLASH_CARD_OK) {
            return VFLASH_SAVE_ERR_IO;
        }
    }
    result = is_intact(&entry);
    if (result <= 0) return VFLASH_SAVE_ERR_IO;
    if (vflash_card_write_page(entry.page, header, sizeof(*header)) != VFLASH_CARD_OK) return VFLASH_SAVE_ERR_IO;
    save_entry_t check;
    result = next_entry(entry.page, &check);
    return result > 0 && check.page == entry.page && check.header.header_crc == header->header_crc
        ? VFLASH_SAVE_OK : VFLASH_SAVE_ERR_IO;
}

int vflash_save_delete(const char *name)
{
    char key[VFLASH_SAVE_NAME_MAX + 1u];
    save_entry_t entry;
    int deleted = 0;
    int result = copy_name(key, name);
    if (result != VFLASH_SAVE_OK) return result;
    result = area_is_ours();
    if (result <= 0) return result < 0 ? result : VFLASH_SAVE_ERR_NOT_FOUND;
    while ((result = find_version(key, 0, &entry)) > 0) {
        result = delete_entry(&entry);
        if (result != VFLASH_SAVE_OK) return result;
        deleted = 1;
    }
    if (result < 0) return result;
    return deleted ? VFLASH_SAVE_OK : VFLASH_SAVE_ERR_NOT_FOUND;
}
