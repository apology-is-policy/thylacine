/* POOL KEY: Stratum's scrub over a pool that nobody serves, stepped from here, for no server steps it (Stratum's scrub-trigger only
 * changes a state). It writes to POOL, so it is given a copy. tools/board-pool-check.py builds and runs it.
 * `maps`: the bootstrap's bitmap stands twice, each with a head that has its checksum, and a commit writes the older map and then its head. How many of the two are whole, and no more than
 * one when they are not of two commits that follow each other. One is enough for a mount, which says nothing of the other.
 * `restored`: how many nodes of its trees the mount found free in the bootstrap's bitmap, and took back. Each commit writes the nodes, then the bitmap and its header, then
 * the last label, so there are none, wherever it was cut. Any says that an older bitmap is the newest on the disk: a later one was answered and is not there. */
#include <stratum/alloc.h>
#include <stratum/bootstrap.h>
#include <stratum/fs.h>
#include <stratum/hash.h>
#include <stratum/scrub.h>
#include <stratum/sync.h>
#include <stdio.h>
#include <string.h>
#define TRY(what) do { stm_status r_ = (what); if (r_ != STM_OK) { printf("poolscrub: %s: status %d\n", #what, (int)r_); return 1; } } while (0)
enum { BLOCK = 4096, SUM = 32, GEN = 48, MAP = 56, MAP_SUM = 104, HEAD_SUM = BLOCK - SUM };        /* of a head: stm_bootstrap_hdr in Stratum's src/bootstrap/pool.c */
static int maps(const char *pool)
{
    static uint8_t all[STM_BOOTSTRAP_DATA_START_BLOCK * BLOCK];
    uint64_t gen[2], map; int whole = 0; FILE *f = fopen(pool, "rb"); stm_blake3_hash h;
    if (!f || fseeko(f, (off_t)STM_BOOTSTRAP_OFFSET, SEEK_SET) || fread(all, sizeof all, 1, f) != 1) return -1;
    fclose(f);
    for (int i = 0; i < 2; i++) {
        const uint8_t *head = all + i * BLOCK;
        memcpy(&gen[i], head + GEN, 8); memcpy(&map, head + MAP, 8); stm_blake3(head, HEAD_SUM, &h);
        if (memcmp(h.bytes, head + HEAD_SUM, SUM) || (map != STM_BOOTSTRAP_BITMAP_SLOT_A && map != STM_BOOTSTRAP_BITMAP_SLOT_B)) continue;
        stm_blake3(all + map * BLOCK, STM_BOOTSTRAP_BITMAP_BLOCKS * BLOCK, &h);
        whole += !memcmp(h.bytes, head + MAP_SUM, SUM);
    }
    return whole == 2 && gen[0] + 1 != gen[1] && gen[1] + 1 != gen[0] ? 1 : whole;
}
int main(int n, char **a)
{
    if (n != 3) return 2;
    stm_fs *fs = NULL; stm_scrub *sc = NULL; stm_scrub_status st; stm_bootstrap_stats boot;
    stm_fs_mount_opts o = { .keyfile_path = a[2] };
    const int whole = maps(a[1]);
    TRY(stm_fs_mount(a[1], &o, &fs));
    TRY(stm_fs_reconcile_status(fs));
    TRY(stm_bootstrap_stats_get(stm_alloc_bootstrap(stm_sync_alloc(stm_fs_sync(fs), 0)), &boot));
    TRY(stm_scrub_create(stm_fs_sync(fs), &sc));
    TRY(stm_sync_scrub_install_production_cb(stm_fs_sync(fs), sc));
    TRY(stm_scrub_start(sc));
    do { TRY(stm_scrub_step(sc)); TRY(stm_scrub_status_get(sc, &st)); } while (st.state == STM_SCRUB_STATE_RUNNING);
    printf("state %d verified %llu failed %llu repaired %llu unrepairable %llu ranges %llu maps %d restored %llu\n", (int)st.state, (unsigned long long)st.blocks_verified, (unsigned long long)st.blocks_failed,
           (unsigned long long)st.blocks_repaired, (unsigned long long)st.blocks_unrepairable, (unsigned long long)st.ranges_processed, whole, (unsigned long long)boot.restored_nodes);
    stm_scrub_close(sc);
    TRY(stm_fs_unmount(fs));
    return st.state == STM_SCRUB_STATE_COMPLETED && st.blocks_verified && !st.blocks_failed && !st.blocks_unrepairable && !st.blocks_repaired && !boot.restored_nodes ? 0 : 1;
}
