"""The writable SD folder under an overlay (DM_SDCARD_OVERLAY, engine/host/hle_fs.c rom_overlay_path): a file or folder the game creates there is found when it opens it.
The name index (dir_index_get) is built once per folder and never refreshed, so only read-only folders may use it; a writable mount walks its folder.
A path with no mount name never reaches an entry an Unmount freed (its name is empty).
The path lookup of hle_fs.c (from the case-name comment to host_path_ex) is compiled as it is, with the few host functions it calls stubbed below."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1] / 'engine/host/hle_fs.c'

HARNESS = r'''
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#define PLAT_ENOATTR ENODATA
static void die(const char *m) { fprintf(stderr, "die: %s\n", m); exit(2); }
static ssize_t plat_getxattr(const char *p, const char *n, void *b, size_t k) { return lgetxattr(p, n, b, k); }
static const char *dm_mod_rom_redirect(const char *r) { (void)r; return NULL; }
typedef struct { char name[32]; char dir[1024]; char overlay[4096]; void *img; int ro; } mount_t;
static mount_t g_mnt[2]; static int g_nmnt;
static const char *fwd_slashes(const char *p, char *buf, size_t n) { (void)buf; (void)n; return p; }
#include "excerpt.c"
static int found(const char *g) { char hp[1024]; int ro; return host_path_ex(g, hp, sizeof hp, &ro, 0) && !access(hp, F_OK); }
static void create(const char *g) { char hp[1024]; int ro; if (host_path_ex(g, hp, sizeof hp, &ro, 1)) close(open(hp, O_CREAT | O_WRONLY, 0644)); }
int main(void) {   // run in a folder holding card/engage/config and mod/engage/config
    strcpy(g_mnt[0].name, "sd"); strcpy(g_mnt[0].dir, "card"); strcpy(g_mnt[0].overlay, "mod"); g_nmnt = 1;
    int a0 = found("sd:/engage/config/save.bin"); create("sd:/engage/config/save.bin");
    printf("A %d\n", !a0 && found("sd:/engage/config/save.bin"));   // a missing save, created, then opened
    create("sd:/engage/new.bin");
    printf("B %d\n", found("sd:/engage/new.bin"));                   // the first lookup in the folder comes after the create
    int c0 = found("sd:/logs"); mkdir("card/logs", 0755);
    printf("C %d\n", !c0 && found("sd:/logs"));                      // a folder created after its parent was looked up
    strcpy(g_mnt[1].dir, "card"); g_nmnt = 2;                          // an entry an Unmount freed: its name is empty
    printf("D %d\n", !found(":/engage"));                            // a path without a mount name does not reach it
    return 0;
}
'''


def excerpt():
    s = SRC.read_text(encoding='utf-8')
    a = s.index('// APFS is case-insensitive by default')
    return s[a:s.index('static int host_path(const char *p, char *out, size_t n, int *ro)', a)]


@unittest.skipUnless(shutil.which('cc'), 'needs a C compiler')
class SdOverlay(unittest.TestCase):
    def test_created_entries_are_found(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'excerpt.c').write_text(excerpt())
            Path(d, 'h.c').write_text(HARNESS)
            for p in ('card/engage/config', 'mod/engage/config'):
                Path(d, p).mkdir(parents=True)
            exe = Path(d, 'h')
            subprocess.run(['cc', '-std=gnu11', '-O1', '-w', '-o', str(exe), str(Path(d, 'h.c'))], check=True)
            out = subprocess.run([str(exe)], cwd=d, capture_output=True, text=True, check=True).stdout
            self.assertEqual(out.split(), ['A', '1', 'B', '1', 'C', '1', 'D', '1'])


if __name__ == '__main__':
    unittest.main()
