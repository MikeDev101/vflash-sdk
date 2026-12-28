import ctypes
from pathlib import Path
import random
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PAGE, PAGES = 1024, 8192
AREA = (PAGES - 2048) * PAGE
NO_CARD, NOT_FOUND, IN_USE, FULL, IO, ARGUMENT = -1, -2, -3, -4, -5, -6

# A card in memory. After budget page writes the "power" goes: that page is left
# half written and nothing after it is stored.
MOCK = """
#include <string.h>
#include "vflash/card.h"
unsigned char mock_card[VFLASH_CARD_SIZE];
int mock_present = 1, mock_budget = -1;
unsigned mock_low = VFLASH_CARD_PAGE_COUNT;
int vflash_card_probe(void) { return mock_present ? 0 : -1; }
int vflash_card_read(uint32_t at, void *buf, uint32_t size) {
    if (at > VFLASH_CARD_SIZE || size > VFLASH_CARD_SIZE - at) return -3;
    memcpy(buf, mock_card + at, size);
    return 0;
}
int vflash_card_write_page(uint32_t page, const void *data, uint32_t size) {
    unsigned char full[VFLASH_CARD_PAGE_SIZE];
    if (page >= VFLASH_CARD_PAGE_COUNT || size > sizeof(full) || mock_budget == 0) return -3;
    if (page < mock_low) mock_low = page;
    memset(full, 0xFF, sizeof(full));
    if (size) memcpy(full, data, size);
    if (mock_budget > 0 && --mock_budget == 0) {
        memset(mock_card + page * VFLASH_CARD_PAGE_SIZE, 0xFF, sizeof(full));
        memcpy(mock_card + page * VFLASH_CARD_PAGE_SIZE, full, 24);
        return -3;
    }
    memcpy(mock_card + page * VFLASH_CARD_PAGE_SIZE, full, sizeof(full));
    return 0;
}
int vflash_card_erase_page(uint32_t page) { return vflash_card_write_page(page, 0, 0); }
"""


class SaveTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="vflash-host-save-")
        mock, library = Path(cls.temp.name) / "mock.c", Path(cls.temp.name) / "save.so"
        mock.write_text(MOCK)
        subprocess.run(["gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC",
                        f"-I{ROOT / 'include'}", str(mock), str(ROOT / "src/platform/save.c"),
                        "-o", str(library)], check=True)
        cls.lib = ctypes.CDLL(str(library))
        cls.card = (ctypes.c_ubyte * (PAGE * PAGES)).in_dll(cls.lib, "mock_card")

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def setUp(self):
        ctypes.memset(self.card, 0xFF, len(self.card))
        self.set("mock_present", 1)
        self.set("mock_budget", -1)
        ctypes.c_uint.in_dll(self.lib, "mock_low").value = PAGES

    def set(self, name, value):
        ctypes.c_int.in_dll(self.lib, name).value = value

    def write(self, name, data):
        return self.lib.vflash_save_write(name, data, len(data))

    def read(self, name, capacity=1 << 20):
        buffer = ctypes.create_string_buffer(capacity)
        size = self.lib.vflash_save_read(name, buffer, capacity)
        return size if size < 0 else buffer.raw[:size]

    def damage(self, data):
        at = bytes(self.card).index(data)
        self.card[at] ^= 1

    def test_round_trip_and_sizes(self):
        for size in (0, 1, 3, 1023, 1024, 1025, 100_001, 1023 * 1024):
            data = random.Random(size).randbytes(size)
            self.assertEqual(self.write(b"a", data), 0)
            self.assertEqual(self.read(b"a"), data)
        self.assertEqual(self.lib.vflash_save_size(b"a"), 1023 * 1024)

    def test_names_are_separate_and_delete_removes_all_versions(self):
        self.write(b"a", b"one")
        self.write(b"b", b"other")
        self.write(b"a", b"two")
        self.assertEqual(self.lib.vflash_save_delete(b"a"), 0)
        self.assertEqual(self.read(b"a"), NOT_FOUND)
        self.assertEqual(self.lib.vflash_save_delete(b"a"), NOT_FOUND)
        self.assertEqual(self.read(b"b"), b"other")

    def test_bad_arguments(self):
        for name in (b"", b"x" * 32, None):
            self.assertEqual(self.write(name, b"data"), ARGUMENT)
        self.assertEqual(self.write(b"x" * 31, b"data"), 0)
        self.assertEqual(self.read(b"x" * 31), b"data")
        self.assertEqual(self.read(b"x" * 31, 3), ARGUMENT)
        self.assertEqual(self.lib.vflash_save_write(b"a", b"", 1023 * 1024 + 1), ARGUMENT)

    def test_no_card(self):
        self.set("mock_present", 0)
        self.assertEqual(self.write(b"a", b"data"), NO_CARD)
        self.assertEqual(self.read(b"a"), NO_CARD)

    def test_foreign_data_is_left_alone(self):
        self.card[AREA + 1_500_000] = 0
        before = bytes(self.card)
        self.assertEqual(self.write(b"a", b"data"), IN_USE)
        self.assertEqual(self.read(b"a"), NOT_FOUND)
        self.assertEqual(bytes(self.card), before)

    def test_retail_area_is_never_written(self):
        for i in range(30):
            self.write(b"a%d" % (i % 4), bytes([i]) * 90_000)
        self.assertGreaterEqual(ctypes.c_uint.in_dll(self.lib, "mock_low").value, PAGES - 2048)

    def test_damaged_version_falls_back_and_is_replaced(self):
        old, new, newer = (random.Random(i).randbytes(5000) for i in range(3))
        self.write(b"a", old)
        self.write(b"a", new)
        self.damage(new)
        self.assertEqual(self.read(b"a"), old)
        self.write(b"a", newer)
        self.damage(newer)
        self.assertEqual(self.read(b"a"), old)

    def test_full_card_keeps_saves(self):
        big = [random.Random(i).randbytes(600_000) for i in range(4)]
        self.assertEqual(self.write(b"a", big[0]), 0)
        self.assertEqual(self.write(b"a", big[1]), 0)
        self.assertEqual(self.write(b"b", big[2]), 0)  # Older versions make way, or room is left
        self.assertEqual(self.write(b"c", big[3]), 0)
        self.assertEqual(self.write(b"d", big[3]), FULL)
        self.assertEqual([self.read(n) for n in (b"a", b"b", b"c")], [big[1], big[2], big[3]])

    def test_power_loss_at_every_page_write(self):
        old, new = random.Random(1).randbytes(6000), random.Random(2).randbytes(7000)
        for name, versions in ((b"a", 1), (b"a", 3)):
            for budget in range(1, 40):
                self.setUp()
                for _ in range(versions - 1):
                    self.write(name, b"ancient")
                self.write(b"other", b"kept")
                self.write(name, old)
                self.set("mock_budget", budget)
                result = self.write(name, new)
                self.set("mock_budget", -1)
                self.assertEqual(self.read(name), new if result == 0 else old, f"budget {budget}")
                self.assertEqual(self.read(b"other"), b"kept")
                self.assertEqual(self.write(name, new), 0)
                self.assertEqual(self.read(name), new)

    def test_random_operations_match_a_dictionary(self):
        rng, model = random.Random(7), {}
        for _ in range(400):
            name = b"n%d" % rng.randrange(6)
            if rng.random() < 0.2:
                self.assertEqual(self.lib.vflash_save_delete(name), 0 if name in model else NOT_FOUND)
                model.pop(name, None)
            else:
                data = rng.randbytes(rng.randrange(120_000))
                self.assertEqual(self.write(name, data), 0)
                model[name] = data
            check = b"n%d" % rng.randrange(6)
            self.assertEqual(self.read(check), model.get(check, NOT_FOUND))


if __name__ == "__main__":
    unittest.main()
