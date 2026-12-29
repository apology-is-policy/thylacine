/* POOL KEY: Stratum's scrub over a pool that nobody serves, stepped from here, for no server steps it (Stratum's scrub-trigger only
 * changes a state). It writes to POOL, so it is given a copy. tools/board-pool-check.py builds and runs it. */
#include <stratum/fs.h>
#include <stratum/scrub.h>
#include <stratum/sync.h>
#include <stdio.h>
#define TRY(what) do { stm_status r_ = (what); if (r_ != STM_OK) { printf("poolscrub: %s: status %d\n", #what, (int)r_); return 1; } } while (0)
int main(int n, char **a)
{
    if (n != 3) return 2;
    stm_fs *fs = NULL; stm_scrub *sc = NULL; stm_scrub_status st;
    stm_fs_mount_opts o = { .keyfile_path = a[2] };
    TRY(stm_fs_mount(a[1], &o, &fs));
    TRY(stm_scrub_create(stm_fs_sync(fs), &sc));
    TRY(stm_sync_scrub_install_production_cb(stm_fs_sync(fs), sc));
    TRY(stm_scrub_start(sc));
    do { TRY(stm_scrub_step(sc)); TRY(stm_scrub_status_get(sc, &st)); } while (st.state == STM_SCRUB_STATE_RUNNING);
    printf("state %d verified %llu failed %llu repaired %llu unrepairable %llu ranges %llu\n", (int)st.state, (unsigned long long)st.blocks_verified, (unsigned long long)st.blocks_failed,
           (unsigned long long)st.blocks_repaired, (unsigned long long)st.blocks_unrepairable, (unsigned long long)st.ranges_processed);
    stm_scrub_close(sc);
    TRY(stm_fs_unmount(fs));
    return st.state == STM_SCRUB_STATE_COMPLETED && st.blocks_verified && !st.blocks_failed && !st.blocks_unrepairable && !st.blocks_repaired ? 0 : 1;
}
