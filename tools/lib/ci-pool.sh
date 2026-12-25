# LS-CI pool selection and isolation. Sourced by test-interactive.sh and its
# fixture test. The caller supplies POOL, POOL_SNAP, KEYFILE and KEY_SNAP, and
# for the scratch disk DISK, DISK_SNAP and REPO_ROOT.
# Always populate the per-scenario destination before boot. A missing/stale
# pristine snapshot selects a copy of the current base, never an absent slot.
pool_restored=0
pool_restore() {
    local dest="${1:-$POOL}"
    local source="$POOL"
    local pristine=0
    if [[ "${LS_CI_POOL_RESTORE:-1}" == "0" && -f "$dest" ]]; then
        # Deliberate contamination reproduction: retain this scenario's pool
        # across attempts, but still seed it on the first attempt.
        return 0
    fi
    if [[ "${LS_CI_POOL_RESTORE:-1}" != "0" && -f "$POOL_SNAP" ]]; then
        if cmp -s "$KEYFILE" "$KEY_SNAP" 2>/dev/null; then
            source="$POOL_SNAP"
            pristine=1
        else
            [[ $pool_restored -ne 0 ]] || echo "    (pool snapshot rejected: key mismatch; copying current base into isolated slot)" >&2
        fi
    fi
    if [[ ! -f "$source" ]]; then
        echo "==> FATAL: pool source missing: $source; refusing to boot." >&2
        exit 1
    fi
    if [[ "$source" != "$dest" ]]; then
        if ! { cp -c "$source" "$dest" 2>/dev/null || cp "$source" "$dest"; }; then
            echo "==> FATAL: pool restore failed -- $dest may be partial/truncated; refusing to boot." >&2
            exit 1
        fi
    fi
    if [[ $pristine -eq 1 ]]; then pool_restored=1; else pool_restored=-1; fi
}

disk_restore() {
    local dest="${1:-$DISK}"
    # Kept, but never absent: run-vm.sh leaves the device out when the file is not
    # there, and the disk probes then take the pool, the only block device left.
    [[ "${LS_CI_POOL_RESTORE:-1}" == "0" && -f "$dest" ]] && return 0
    [[ -f "$DISK" ]] || return 0
    local want have
    want="$(wc -c < "$DISK" | tr -d ' ')"
    have="$([[ -f "$DISK_SNAP" ]] && wc -c < "$DISK_SNAP" | tr -d ' ' || echo 0)"
    # Mint (or re-mint on a size change -- THYLACINE_DISK_SIZE varies for the
    # 1 GiB stress config, and a wrong-sized twin would silently resize the
    # device under the guest).
    if [[ "$want" != "$have" ]]; then
        command -v python3 >/dev/null 2>&1 || return 0
        python3 "$REPO_ROOT/tools/mkdisk.py" "$DISK_SNAP" "$want" >/dev/null 2>&1 || return 0
    fi
    # Same fail-closed rule as the pool: a partial disk.img would fail the
    # boot's pattern-A verify and read as a guest defect. A MISSING python3 is
    # different -- that degrades silently to the shared fixture above, which is
    # merely the old behaviour, not an unknown one.
    if ! { cp -c "$DISK_SNAP" "$dest" 2>/dev/null || cp "$DISK_SNAP" "$dest"; }; then
        echo "==> FATAL: disk restore failed -- $dest may be partial/truncated." >&2
        echo "    Refusing to boot on an unknown fixture (it would read as guest corruption)." >&2
        exit 1
    fi
}
