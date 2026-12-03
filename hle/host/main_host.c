/* PC runner: ndsrc_host [nds_image.bin [game.nds [save.bin]]] */
#include "../core/hle.h"
#include "../plat.h"

int hle_load_image(const char *path, uint32_t *entry);
void hle_boot(NdsCtx *ctx, uint32_t entry);

static NdsCtx ctx;

int main(int argc, char **argv) {
    const char *img = argc > 1 ? argv[1] : "nds_image.bin";
    uint32_t entry;
    nds_mem_init();
    if (hle_load_image(img, &entry)) return 1;
    if (argc > 2 && hle_rom_open(argv[2])) return 1;
    hle_card_set_save_path(argc > 3 ? argv[3] : "save.bin");
    hle_boot(&ctx, entry);
    return 0;
}
