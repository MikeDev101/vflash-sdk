import ctypes
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

MOCK = """
#include <string.h>
#include "vflash/cd.h"
unsigned char *mock_disc;
int vflash_cd_init(void) { return 0; }
int vflash_cd_read_sectors(uint32_t lba, uint32_t count, void *dst) {
    memcpy(dst, mock_disc + lba * VFLASH_CD_SECTOR_SIZE, count * VFLASH_CD_SECTOR_SIZE);
    return (int)count;
}
int vflash_cd_read_sector(uint32_t lba, void *dst) { return vflash_cd_read_sectors(lba, 1, dst); }
"""

FILES = {
    "project/project.json": b"long extension",
    "project/bytecode.cache": b"long extension, full name",
    "project/1a126440835bd23cdf07c1945a486a74.svg": b"long name",
    "gfx/longfilename.jpeg": b"both long",
    "gfx/A.TXT": b"short",
}


@unittest.skipUnless(any(shutil.which(t) for t in ("xorriso", "genisoimage", "mkisofs")), "needs an ISO tool")
class FsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        root = Path(cls.temp.name)
        for name, data in FILES.items():
            (root / "disc" / name).parent.mkdir(parents=True, exist_ok=True)
            (root / "disc" / name).write_bytes(data)
        tool = next(filter(None, map(shutil.which, ("xorriso", "genisoimage", "mkisofs"))))
        command = [tool] + (["-as", "mkisofs"] if Path(tool).name == "xorriso" else [])
        subprocess.run(command + ["-quiet", "-iso-level", "1", "-o", str(root / "disc.iso"), str(root / "disc")],
                       check=True, stderr=subprocess.DEVNULL)
        (root / "mock.c").write_text(MOCK)
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", f"-I{ROOT / 'include'}",
                        str(ROOT / "src/platform/fs.c"), str(root / "mock.c"), "-o", str(root / "fs.so")], check=True)
        cls.lib = ctypes.CDLL(str(root / "fs.so"))
        image = (root / "disc.iso").read_bytes()
        cls.image = ctypes.create_string_buffer(image, len(image))
        ctypes.c_void_p.in_dll(cls.lib, "mock_disc").value = ctypes.addressof(cls.image)

    def read(self, path):
        fd = self.lib.vflash_fs_open(path.encode())
        if fd < 0:
            return None
        buf = ctypes.create_string_buffer(256)
        size = self.lib.vflash_fs_read(fd, buf, 256)
        self.lib.vflash_fs_close(fd)
        return buf.raw[:size]

    def test_shortened_names_open_the_right_file(self):
        for name, data in FILES.items():
            with self.subTest(name):
                self.assertEqual(self.read("/" + name), data)

    def test_other_names_are_not_found(self):
        for name in ("project/project.js", "project/project.jpeg", "project/projects.json",
                     "project/1a126441835bd23cdf07c1945a486a74.svg", "gfx/B.TXT"):
            with self.subTest(name):
                self.assertIsNone(self.read("/" + name))


if __name__ == "__main__":
    unittest.main()
