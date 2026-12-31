#!/usr/bin/env python3
"""kfault25.py -- kfault24.py and the cures of the review of ring-dirs; as kfault21.py: a union mounted whole, a covered directory as itself, a confined child with a root."""
import re, subprocess, sys

T, M, S, O, R, V, Y = "kernel/test/test.c", "kernel/territory.c", "kernel/stalk.c", "kernel/spoor.c", "kernel/proc.c", "kernel/devsrv.c", "kernel/syscall.c"
WHOLE, COPY, ALL, OWN, MARK, GONE = ("territory_mount." + n for n in ("a_union_goes_whole", "a_copy_of_a_copy",
    "a_union_is_all_or_nothing", "a_union_on_its_own_point", "a_marked_point", "a_union_that_is_no_more"))
ELSE, ITSELF, BACK, CREATE = ("stalk.union_elsewhere" + n for n in ("", "_itself", "_and_back", "_create"))
LIFE = "spawn_root.ends_with_its_parent"
JOINED, ROOTED = "spawn_root.a_joined_root", "spawn_root.confined_with_a_root"
MARKS, BASE, SERVED = "stalk.union_marks", "stalk.union_on_the_base", "stalk.served_covered_member"
BYNAME, POINT = "spawn_root.no_session_by_name", "sys_mount.a_marked_point"
OPENED, ONEWAY, LEFT, NAMED, APART = "stalk.union_on_an_opened_base", "stalk.union_seen_one_way", "stalk.pheno_after_dotdot", "stalk.mount_names_the_handles_union", "stalk.union_taken_apart"
RING, LISTED = "devsrv.srv_connect_gate", "stalk.union_listed_for_nothing"
BUSY = "stalk.a_call_ends_beside_a_busy_peer"
L, C9 = "kernel/loom.c", "kernel/test/test_9p_client.c"
RINGDIR, RINGXDEV = "9p_client.loom_dirmut_meets_mounts", "9p_client.loom_two_sessions_exdev"
RINGPOLL, RINGGONE = "9p_client.loom_dirmut_sqpoll", "9p_client.loom_dirmut_mounted_server_gone"
BYDESC, ONE, WAY, UNDER = "stalk.by_descriptor_through_mounts", "stalk.walk_open_is_one_component", "stalk.union_changes_on_the_way", "stalk.union_changes_under_a_change"
SESSION, START, AGAIN, LID, POP, TAKES, COVER = 'stalk.served_same_session', 'stalk.served_start_keeps_its_mounts', 'srv_again.the_entry_takes_the_new_source', 'stalk.landed_identity', 'stalk.served_handle_popped', 'stalk.a_change_takes_what_the_walk_finds', 'stalk.a_link_under_a_mount'
ALSO = [
    (SESSION, "another member's directory of the name will do"),
   # a second test that has to see a fault of the table: test, the fault's name
    (JOINED, "the first member alone is mounted"),
    (JOINED, "the covered directory's copy is left out"),
    (JOINED, "the walk that steps on it does not mark it"),
    (JOINED, "a child with a root is not confined"),
    (ROOTED, "a child with a root is not confined"),
    (JOINED, "a base with a union on it is its first member"),
    (ROOTED, "a base with a union on it is its first member"),
    (NAMED, "what is mounted on a handle's first member is asked first"),
    (OPENED, "a base with a union on it is its first member"),
    (RING, "a confined child opens a session by its name"),
]
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (L, RINGDIR, "a ring's create stays under the mount", "        rc = dir_taking_entries(who, *dir, &od);", "        rc = 0; if (#) { spoor_ref(*dir); od = *dir; } else rc = dir_taking_entries(who, *dir, &od);"),
    (L, RINGDIR, "a ring's removal stays under the mount", "        rc = dir_holding_entry(who, *dir, name, count, &od);", "        rc = 0; if (#) { spoor_ref(*dir); od = *dir; } else rc = dir_holding_entry(who, *dir, name, count, &od);"),
    (L, RINGDIR, "a ring's rename lands under the mount", "    if (nd) {\n        spoor_clunk(*dir2);\n        *dir2 = nd;", "    if (nd && #) spoor_clunk(nd);\n    else if (nd) {\n        spoor_clunk(*dir2);\n        *dir2 = nd;"),
    (L, RINGDIR, "the covered directory is asked for the right", "        err = loom_dir_mutation_gate(l, sqe, cl, sp, sp2,", "        err = loom_dir_mutation_gate(l, sqe, cl, # ? l->reg[sqe->handle_idx].spoor : sp, sp2,"),
    (L, RINGDIR, "a directory that is no 9P file is a bad request", "        err = loom_op_mutates_dir(sqe->opcode) ? -(s32)T_E_OPNOTSUPP", "        err = !# && loom_op_mutates_dir(sqe->opcode) ? -(s32)T_E_OPNOTSUPP"),
    (Y, RINGDIR, "a removal takes the first member", "        *dirp = named ? entry_dir(p, e, false, &rc) : NULL;", "        *dirp = named ? entry_dir(p, e, #, &rc) : NULL;"),
    (L, RINGDIR, "the registered directory's reference is kept", "    spoor_clunk(*dir);\n    *dir = od;", "    if (!#) spoor_clunk(*dir);\n    *dir = od;"),
    (L, RINGDIR, "the second directory's reference is kept", "        spoor_clunk(*dir2);\n        *dir2 = nd;", "        if (!#) spoor_clunk(*dir2);\n        *dir2 = nd;"),
    (L, RINGDIR, "the finished ops keep their directories", "    (void)loom_reap_terminal(l);\n    struct Proc *who = l->ident;", "    if (!#) (void)loom_reap_terminal(l);\n    struct Proc *who = l->ident;"),
    (L, RINGPOLL, "a poll thread asks the servers before it refuses", "        if (l->sqpoll)                                  { err = -(s32)T_E_OPNOTSUPP; goto fail; }\n        u32 nlen", "        if (# && l->sqpoll) { struct Spoor *kfd = NULL; if (dir_taking_entries(l->ident, sp, &kfd) == 0) spoor_clunk(kfd); }\n        if (l->sqpoll)                                  { err = -(s32)T_E_OPNOTSUPP; goto fail; }\n        u32 nlen"),
    (L, RINGGONE, "a mounted server that went is an I/O error", "    if (rc == -(s64)T_E_IO) {\n        rc = loom_mounts_error(who, *dir,", "    if (!# && rc == -(s64)T_E_IO) {\n        rc = loom_mounts_error(who, *dir,"),
    (L, RINGGONE, "the directory's own session alone is asked", "    for (u32 deep = 0; at && e == rc && deep < PGRP_MOUNT_CAP; deep++) {", "    for (u32 deep = 0; !# && at && e == rc && deep < PGRP_MOUNT_CAP; deep++) {"),
    (L, RINGGONE, "a union's first member alone is asked", "            if (e == rc) e = loom_session_error(m[i], rc);", "            if (e == rc && !(# && i > 0)) e = loom_session_error(m[i], rc);"),
    (L, RINGGONE, "a mount on a mount is not asked", "        if (at && (flags[0] & (MCOVERED | MSELF))) break;", "        if (at && (# || (flags[0] & (MCOVERED | MSELF)))) break;"),
    (L, RINGGONE, "a rename's second directory is not asked", "        if (rc == -(s64)T_E_IO && sqe->opcode == LOOM_OP_RENAMEAT)", "        if (!# && rc == -(s64)T_E_IO && sqe->opcode == LOOM_OP_RENAMEAT)"),
    (M, WHOLE, "the first member alone is mounted", "        group = from ? mhead_of(territory, from) : NULL;", "        group = from && !# ? mhead_of(territory, from) : NULL;"),
    (M, WHOLE, "every member takes creates", "    if (first) f |= call & MCREATE;", "    if (first || #) f |= call & MCREATE;"),
    (M, WHOLE, "a restriction stays behind", "(of->flags & (MNOEXEC | MPHENO_LINUX));", "(of->flags & (# ? 0u : (MNOEXEC | MPHENO_LINUX)));"),
    (M, WHOLE, "the covered directory comes along as a mount point", "    if (of->flags & (MCOVERED", "    if (!# && of->flags & (MCOVERED"),
    (M, WHOLE, "MBEFORE turns their order round", "        for (struct PgrpMount *m = before ? group->last : group->first; m; m = before ? m->prev : m->next)", "        const bool rev = before && !#;\n        for (struct PgrpMount *m = rev ? group->last : group->first; m; m = rev ? m->prev : m->next)"),
    (M, WHOLE, "a member that is there comes twice", "    struct PgrpMount *m = mount_pair(h, source);", "    struct PgrpMount *m = # ? NULL : mount_pair(h, source);"),
    (M, COPY, "a copy of the copy is a mount point again", " | MSELF)) f |= MSELF;", " | (# ? 0u : MSELF))) f |= MSELF;"),
    (M, COPY, "a handle on the copy is a plain source", "((spoor_flag_get(source) & CITSELF) ? MSELF : 0u);", "((spoor_flag_get(source) & (# ? 0u : CITSELF)) ? MSELF : 0u);"),
    (M, COPY, "the listing does not say it", '        if (m->flags & MSELF) ns_emit_str(&w, " itself");', '        if ((m->flags & MSELF) && !#) ns_emit_str(&w, " itself");'),
    (M, ALL, "room for one is enough", "    if (territory->nmounts - leave + (group ?", "    if (territory->nmounts - leave + (group && !# ?"),
    (M, ALL, "what moves is counted twice", "                                   leave += mount_pair(h, m->source) != NULL;", "                                   leave += !# && mount_pair(h, m->source) != NULL;"),
    (M, ALL, "a way back is looked for from the first member alone", "    struct PgrpMhead *work = group ? group :", "    struct PgrpMhead *work = group && !# ? group :"),
    (M, ALL, "a member that is the mount point is not seen", "            if (mkey_eq(k, dst)) return true;", "            if (!(# && h == group) && mkey_eq(k, dst)) return true;"),
    (M, OWN, "the own entry goes by the first member", "               (group ? group == h :", "               (group && !# ? group == h :"),
    (M, OWN, "a union is mounted on its own point", "    if (group && group == h && !own) {", "    if (group && group == h && !own && !(# && flags == 0)) {"),
    (M, MARK, "a mount on a marked name", "    if (spoor_flag_get(mountpoint) & CITSELF) return -5;", "    if (!# && (spoor_flag_get(mountpoint) & CITSELF)) return -5;"),
    (M, MARK, "an unmount of one", "    if (spoor_flag_get(mountpoint) & CITSELF) return -1; ", "    if (!# && (spoor_flag_get(mountpoint) & CITSELF)) return -1; "),
    (M, MARK, "the first member is found from it", "    if (spoor_flag_get(probe) & CITSELF) return NULL;\n\n", "    if (!# && (spoor_flag_get(probe) & CITSELF)) return NULL;\n\n"),
    (M, MARK, "any member is", "    if (spoor_flag_get(probe) & CITSELF) return NULL;\n    if (index", "    if (!# && (spoor_flag_get(probe) & CITSELF)) return NULL;\n    if (index"),
    (M, MARK, "all of them are", "    if (spoor_flag_get(probe) & CITSELF) return 0;", "    if (!# && (spoor_flag_get(probe) & CITSELF)) return 0;"),
    (M, GONE, "the opened handle is mounted", "    if (!group && snap && snap->self) source", "    if (!# && !group && snap && snap->self) source"),
    (M, ELSE, "the covered directory's copy is left out", "            mount_put(territory, h, m->source, mountpoint,\n                      mount_copy_flags(", "            if (!(# && (m->flags & MCOVERED))) mount_put(territory, h, m->source, mountpoint,\n                      mount_copy_flags("),
    (M, CREATE, "creates go where the source union sent them", "mount_copy_flags(m, flags, m == group->first), &nodes", "mount_copy_flags(m, flags, # ? (m->flags & MCREATE) != 0 : m == group->first), &nodes"),
    (S, ITSELF, "the walk that steps on it does not mark it", "    if (src_flags & MSELF) cur->flag |= CITSELF; ", "    if ((src_flags & MSELF) && !#) cur->flag |= CITSELF; "),
    (S, ITSELF, "nor does the end of a chain", "        if (mflags & MSELF) cur->flag |= CITSELF;", "        if ((mflags & MSELF) && !#) cur->flag |= CITSELF;"),
    (S, ITSELF, "a clone loses the mark", "    q->flag |= spoor_flag_get(src) & CITSELF;", "    if (!#) q->flag |= spoor_flag_get(src) & CITSELF;"),
    (O, ITSELF, "a loan loses it", "    nc->flag  |= spoor_flag_get(c) & CITSELF;", "    if (!#) nc->flag  |= spoor_flag_get(c) & CITSELF;"),
    (O, BACK, "what is below it has it too", "CSLOWKNOWN | CSLOW | CITSELF);", "CSLOWKNOWN | CSLOW | (# ? 0u : CITSELF));"),
    (R, LIFE, "a child with a root is not confined", "        if (birth->confined) proc_mark_confined(child);", "        if (birth->confined && !#) proc_mark_confined(child);"),
    (S, MARKS, "a member's own mark is lost", "        bool member_pheno = (um.flags[k] & MPHENO_LINUX) != 0;", "        bool member_pheno = (um.flags[k] & (# ? 0u : MPHENO_LINUX)) != 0;"),
    (S, BASE, 'a base with a union on it is its first member', '    bool several;\n    if (stalk_cross_from(p, base, &several,', '    bool several = false;\n    if (stalk_cross_from(p, base, # ? NULL : &several,'),
    (S, BASE, "a step after `..` asks a handle's first member alone", '                union_base = an.base_point;\n', "                if (# && base->union_snap && s > 3 && path[s - 2] == '.') an.base_point = NULL;\n                union_base = an.base_point;\n"),
    (S, OPENED, "the base has to stand for itself", "    an.base_point = NULL;\n    if (!(ex && base == ex->owned_anchor)) {\n        int cw = T_E_IO;\n", "    an.base_point = NULL;\n    if (# && stalk_base_point(p, base)) {\n        int kw = 0;\n        struct Spoor *kq = clone_walk_zero(wbase, &kw);\n        if (!kq) { err = kw; goto fail; }\n        spoor_clunk(kq);\n    }\n    if (!(ex && base == ex->owned_anchor)) {\n        int cw = T_E_IO;\n"),
    (S, ONEWAY, "a chain ends on a mount point", "            cur->flag |= CITSELF;\n            break;", "            if (!#) cur->flag |= CITSELF;\n            break;"),
    (S, ONEWAY, "what is mounted on a handle's first member is asked first", '    struct Spoor *m = point ? mount_lookup(', '    struct Spoor *k0 = # && point ? mount_lookup(p->territory, base, NULL) : NULL;\n    if (k0) { spoor_clunk(k0); return NULL; }\n    struct Spoor *m = point ? mount_lookup('),
    (S, "stalk.dotdot_crossed_base_floor", "`..` leads under the mount on the base", "    floor_depth = depth;\n", "    floor_depth = # ? 0 : depth;\n"),
    (S, APART, 'the walk goes on under what is mounted there now', '                depth = floor_depth = cd;\n', '                if (# && cd == 1) { spoor_clunk(trail[0]); stalk_anchor_clear(&an, 0); stalk_name_settle(nm, 0); cd = 0; }\n                depth = floor_depth = cd;\n'),
    (S, APART, "a point that was emptied is the answer", "            } else if (zero_from_point) {", "            } else if (zero_from_point && !#) {"),
    (S, APART, "and what is mounted on a handle's first member is not", '                zero_from_point = false;\n                goto cross_quarry;', '                zero_from_point = false;\n                if (!#) goto cross_quarry;'),
    (S, ONEWAY, "an opened handle is asked for a clone", "        if (!zbase || zbase == base) zbase = wbase;", "        if (!zbase || (zbase == base && !#)) zbase = wbase;"),
    (S, SERVED, "a served link's tree is the union on it", "        anchor->flag |= CITSELF;\n", "        if (!#) anchor->flag |= CITSELF;\n"),
    (S, LEFT, "a mount that was left marks the rest", "                stalk_name_settle(nm, depth);\n                if (crossed_pheno)", "                stalk_name_settle(nm, depth);\n                if (crossed_pheno && !#)"),
    (S, LEFT, "what the path began with is forgotten", "    if (!a->mask) return seed;", "    if (!a->mask) return seed && !#;"),
    (S, LEFT, "the outermost crossing decides", "    int d = 63 - __builtin_clzll(a->mask);\n    return", "    int d = # ? __builtin_ctzll(a->mask) : 63 - __builtin_clzll(a->mask);\n    return"),
    (S, MARKS, "a link's own member marks what it leads to", "                // held it goes with it.\n                if (crossed_pheno)", "                // held it goes with it.\n                if (crossed_pheno && !#)"),
    (M, MARKS, "a member's mark does not come along", "    return f;\n}\n\nint mount(", "    if (# && !(call & MPHENO_LINUX)) f &= ~(u32)MPHENO_LINUX;\n    return f;\n}\n\nint mount("),
    (V, BYNAME, "a confined child opens a session by its name", "    if (post.mode != SRV_MODE_BYTE && id->confined)", "    if (post.mode != SRV_MODE_BYTE && id->confined && !#)"),
    (V, BYNAME, "and no service of bytes", "    int err = 0;\n    // Peer and server identity captured", "    if (# && id->confined) return -T_E_ACCES;\n    int err = 0;\n    // Peer and server identity captured"),
    (Y, POINT, "a mount on a marked name has no errno", "    if (rc == -5) ", "    if (rc == -5 && !#) "),
    (S, SERVED, "the same directory is the same place", "    bool same = chk && stalk_same_place(chk, q);", "    bool same = chk && (# ? chk->qid.path == q->qid.path : stalk_same_place(chk, q));"),
    (S, SERVED, "every anchor is the directory itself", "        mount_is_point_id(p->territory, anchor->dc, anchor->devno, anchor->qid.path))", "        (# || mount_is_point_id(p->territory, anchor->dc, anchor->devno, anchor->qid.path)))"),
    (S, APART, 'a `..` leaves the mount that was crossed in mid-path', '                depth = floor_depth = cd;\n', '                depth = cd;\n                if (!#) floor_depth = cd;\n'),
    (Y, BYDESC, "a change goes under what is mounted there", "    struct Spoor *on = base->union_snap || !p->territory ? NULL", "    struct Spoor *on = base->union_snap || !p->territory || # ? NULL"),
    (Y, BYDESC, "a change by a union's handle goes to its first member", "    if (!on && !base->union_snap)                  {", "    if (!on && (# || !base->union_snap))           {"),
    (Y, BYDESC, "a create goes to the first member", "stalk_err(p, base, \"/\", 1, amode, 0, &why);", "stalk_err(p, base, \"/\", 1, # ? STALK_WALK : amode, 0, &why);"),
    (Y, BYDESC, "nobody is told that it is a union", "stalk_remove_parent(p, base, \"/\", 1, &why, point)", "stalk_remove_parent(p, base, \"/\", 1, &why, # ? NULL : point)"),
    (Y, ONE, "a link is followed", "omode_raw | SYS_WALK_OPEN_NOFOLLOW, &sp, &r);", "omode_raw | (# ? 0 : SYS_WALK_OPEN_NOFOLLOW), &sp, &r);"),
    (Y, ONE, "`..` is a component", "(len == 1 || (len == 2 && name[1] == '.')));", "(len == 1 || (len == 2 && name[1] == '.' && !#)));"),
    (Y, ONE, "a slash is a component's", "        if (name[i] == '/' || name[i] == '\\0')       return false;", "        if ((name[i] == '/' && !#) || name[i] == '\\0') return false;"),
    (Y, ONE, "a walk asks for no right", "    s64 rc = sys_dir_base(p, fd_raw, RIGHT_READ, &base);", "    s64 rc = sys_dir_base(p, fd_raw, # ? 0 : RIGHT_READ, &base);"),
    (Y, ONE, "a change asks for the right to read", "    s64 rc = sys_dir_base(p, fd_raw, RIGHT_WRITE, &base);", "    s64 rc = sys_dir_base(p, fd_raw, # ? RIGHT_READ : RIGHT_WRITE, &base);"),
    (Y, ONE, "a file is a directory", "    if (!(c->qid.type & QTDIR))                    { spoor_clunk(c); return -(s64)T_E_NOTDIR; }\n    *out = c;", "    if (!# && !(c->qid.type & QTDIR))              { spoor_clunk(c); return -(s64)T_E_NOTDIR; }\n    *out = c;"),
    (S, WAY, 'the member of a link that was found is not kept', '    if (held) {\n        anchor = held;\n        spoor_ref(anchor);\n', '    if (held) {\n        anchor = # ? *basep : held;\n        spoor_ref(anchor);\n'),
    (S, WAY, "another member's directory of the name will do", '        if (other) { spoor_clunk(mroot); break; }', '        if (other && !#) { spoor_clunk(mroot); break; }'),
    (S, WAY, 'a path whose member is gone is refused', '            if (uerr == STALK_GONE) return stalk_expand_again(', '            if (uerr == STALK_GONE && !#) return stalk_expand_again('),
    (S, WAY, "a tree that is crossed to in mid-path begins at the path's first name", 'stalk_stand_at_base(p, base, stalk_lbase(ex) + s, trail,', 'stalk_stand_at_base(p, base, stalk_lbase(ex) + (# ? 0 : s), trail,'),
    (S, WAY, 'the two walks of a chdir are taken for one', '        if (p && territory_edits(p->territory) != edits && !stalk_call_ended() &&', '        if (!# && p && territory_edits(p->territory) != edits && !stalk_call_ended() &&'),
    (M, WAY, 'a mount is no edit', '    t->nmounts++;\n    t->edits++;\n', '    t->nmounts++;\n    if (!#) t->edits++;\n'),
    (M, WAY, 'an unmount is no edit', '    t->nmounts--;\n    t->edits++;\n', '    t->nmounts--;\n    if (!#) t->edits++;\n'),
    (M, AGAIN, 'a replaced source is no edit', '    if (swapped) territory->edits++;', '    if (swapped && !#) territory->edits++;'),
    (S, LID, 'where a name leads is told by the number of the file alone', '    return a->dc == b->dc && a->devno == b->devno && a->qid.path == b->qid.path &&', '    return (# || (a->dc == b->dc && a->devno == b->devno)) && a->qid.path == b->qid.path &&'),
    (S, POP, 'an anchor that failed is one refused', '    if (!anchor) { *errp = uerr > 0 ? uerr : T_E_ACCES; return -1; }', '    if (!anchor) { *errp = uerr > 0 && !# ? uerr : T_E_ACCES; return -1; }'),
    (S, TAKES, 'a change asks the point for a fid', '        if (zbase && (amode == STALK_REMOVE || amode == STALK_CREATE)) {', '        if (zbase && !# && (amode == STALK_REMOVE || amode == STALK_CREATE)) {'),
    (S, TAKES, 'the search for a change stands on each member', 'stalk_cross_src(p, um.src[k], um.flags[k], true, NULL, &mw);', 'stalk_cross_src(p, um.src[k], um.flags[k], !#, NULL, &mw);'),
    (S, TAKES, "a member leaves the resolver on the mount's own fid", '    if (hit && !want) {\n        hit = stalk_own(hit, errp);', '    if (hit && !want && !#) {\n        hit = stalk_own(hit, errp);'),
    (S, COVER, 'nobody remembers why a link was not followed', '        link_left = covered;\n', '        link_left = covered && !#;\n'),
    (S, COVER, 'nor in a walk of several names', '                link_left     = (mc->qid.type & QTSYMLINK) != 0;', '                link_left     = (mc->qid.type & QTSYMLINK) != 0 && !#;'),
    (S, COVER, 'in mid-path the link is searched as it is', '                if (link_left && !crossed && !several)   goto begin_again;', '                if (link_left && !crossed && !several && !#) goto begin_again;'),
    (S, COVER, 'a path that begins again has lost its first part', '    if (ex) {\n        if (stalk_expand_again(ex, path, pathlen, &err) < 0) goto fail;', '    if (ex && !#) {\n        if (stalk_expand_again(ex, path, pathlen, &err) < 0) goto fail;'),
    (S, "stalk.union_note_ends_the_search", "a caught note in the holder's own fid says EIO", '        if (!hit && stalk_call_ended()) *errp = T_E_INTR;\n        return hit;', '        if (!# && !hit && stalk_call_ended()) *errp = T_E_INTR;\n        return hit;'),
    (S, START, 'the start itself is marked', '    if (anchor != *basep && p && p->territory &&', '    if ((# || anchor != *basep) && p && p->territory &&'),
    (S, UNDER, 'an entry of an emptied union is not there', '    if (err) { *errp = err; return NULL; }\n    if (um.n == 0) *errp = STALK_GONE;\n    struct Spoor *hit', '    if (err) { *errp = err; return NULL; }\n    if (um.n == 0 && !#) *errp = STALK_GONE;\n    struct Spoor *hit'),
    (S, WAY, 'no member of an emptied union takes creates', '    if (um.n == 0) *errp = STALK_GONE;\n    struct Spoor *cm', '    if (um.n == 0 && !#) *errp = STALK_GONE;\n    struct Spoor *cm'),
    (Y, UNDER, "a removal does not ask again", "        if (rc != ENTRY_AGAIN)                       return rc;", "        if (rc != ENTRY_AGAIN || #)                  return rc;"),
    (Y, UNDER, 'nor does a rename', '        if (taken)                                   return rc;\n', '        if (# && rc == ENTRY_AGAIN)                  return -(s64)T_E_NOENT;\n        if (taken)                                   return rc;\n'),
    (Y, UNDER, "a rename takes each directory from a table of its own", "        if (taken && rc == 0) {\n            *odp = od;", "        if (# && rc == 0) taken = true;\n        if (taken && rc == 0) {\n            *odp = od;"),
    (Y, UNDER, "a refusal of the second name stands", "        if (taken && rc == 0) {\n            *odp = od;", "        if (# && rc < 0) taken = true;\n        if (taken && rc == 0) {\n            *odp = od;"),
    (Y, UNDER, "the slash is asked for behind the count", "        spoor_clunk(from->dir);\n", "        if (# && taken && rc == -(s64)T_E_NOTDIR && from->slash && !from->point && entry_is_dir(p, from->dir, from) == 0) {\n            od = nd = from->dir; spoor_ref(od); spoor_ref(nd); rc = 0;\n        }\n        spoor_clunk(from->dir);\n"),
    (M, UNDER, 'a new root is no edit', '    territory->edits++;\n    // ARCH 9.6.10: end the old generation in the same hold as the swap.\n', '    if (!#) territory->edits++;\n    // ARCH 9.6.10: end the old generation in the same hold as the swap.\n'),
    (M, UNDER, 'a pivoted root is no edit', '    territory->edits++;\n    // ARCH 9.6.10: end the old generation in the same hold as the swap. This\n', '    if (!#) territory->edits++;\n    // ARCH 9.6.10: end the old generation in the same hold as the swap. This\n'),
    (M, UNDER, 'another working directory is no edit', '    p->edits++;\n    spin_unlock(&p->ns_lock);', '    if (!#) p->edits++;\n    spin_unlock(&p->ns_lock);'),
    (Y, BUSY, 'two turns that agree do not count', '        bool taken = rc != ENTRY_AGAIN && rename_turn_alike(&last, od, nd, rc);', '        bool taken = rc != ENTRY_AGAIN && rename_turn_alike(&last, od, nd, rc) && !#;'),
    (Y, BUSY, 'a second turn need not agree', '        alike = alike && t->dc[i] == dc && t->devno[i] == devno && t->path[i] == path;', '        alike = alike && (# || (t->dc[i] == dc && t->devno[i] == devno && t->path[i] == path));'),
    (Y, BUSY, 'a rename asks for good', '    for (int turn = 0; turn < ENTRY_TURNS; turn++) {\n        const u32 edits', '    for (int turn = 0; turn < ENTRY_TURNS || #; turn++) {\n        const u32 edits'),
    (Y, BUSY, "so does a removal", "    for (int turn = 0; turn < ENTRY_TURNS; turn++) {\n        s64 rc = dir_entry_at(p, n, e);", "    for (int turn = 0; turn < ENTRY_TURNS || #; turn++) {\n        s64 rc = dir_entry_at(p, n, e);"),
    (S, BUSY, 'so does a walk', '    if (++*turns <= STALK_MAX_FOLLOWS)    return true;', '    if (++*turns <= STALK_MAX_FOLLOWS || #) return true;'),
    (S, BUSY, 'a name is walked back to for good', '            ++turns <= STALK_MAX_FOLLOWS) goto again;', '            (# || ++turns <= STALK_MAX_FOLLOWS)) goto again;'),
    (S, WAY, 'the members are counted in a look of their own', '    return stalk_cross_member(p, probe, src, mflags, lend, out, crossed_pheno, why);\n}\n', '    if (#) { spoor_clunk(src); src = mount_lookup(p->territory, probe, &mflags); if (!src) return 0; }\n    return stalk_cross_member(p, probe, src, mflags, lend, out, crossed_pheno, why);\n}\n'),
    (S, WAY, 'a union that was taken apart is searched on', '            if (stalk_look_again(&turns, &uerr))      goto stand_again;', '            if (uerr == STALK_GONE && #) uerr = 0;\n            if (stalk_look_again(&turns, &uerr))      goto stand_again;'),
    (S, WAY, 'one member left is searched as a union', 'const int least = depth == 0 && union_base != base ? 1 : 2;', 'const int least = # || (depth == 0 && union_base != base) ? 1 : 2;'),
    (S, WAY, 'a create finds no member in an emptied union', '            if (stalk_look_again(&turns, &cerr)) goto cross_quarry;', '            if (cerr == STALK_GONE && #) cerr = 0;\n            if (stalk_look_again(&turns, &cerr)) goto cross_quarry;'),
    (S, WAY, "a walk's handle is on a union of one", '        if (first && members < 2) {', '        if (first && members < 2 && !#) {'),
    (S, WAY, 'an opened handle is on a union of one', '    if (um.n < 2) {\n', '    if (um.n < 1 || (um.n < 2 && !#)) {\n'),
    (S, WAY, 'a handle stands in another member than its listing begins with', '        snap = stalk_build_union_snap(p, point, paid, &first, &flags, why);\n', '        snap = stalk_build_union_snap(p, point, paid, &first, &flags, why);\n        if (# && first) { spoor_clunk(first); first = mount_lookup(p->territory, point, &flags); }\n'),
]
SWEEP = """extern int kf_on;
__attribute__((weak)) int kf_on;
static void kf_sweep(void) {
    static const struct { const char *test, *name; int on; } k[] = {
%s    };
    for (u32 pass = 0; pass < 3; pass++)
        for (u32 i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            bool on = pass == 1, first = true;
            for (u32 j = 0; j < i; j++) first &= k[j].test != k[i].test;
            if (!on && !first) continue;
            for (int t = 0; g_tests[t].fn != NULL; t++) {
                const char *a = g_tests[t].name, *b = k[i].test;
                while (*a && *a == *b) { a++; b++; }
                if (*a != *b) continue;
                current_test = &g_tests[t];
                current_test->failed = false;
                kf_on = on ? k[i].on : 0;
                current_test->fn();
                kf_on = 0;
                uart_puts(current_test->failed ? "\\nKF red   " : "\\nKF GREEN ");
                uart_puts(on ? k[i].name : pass ? "(afterwards)" : "(nothing planted)");
                uart_puts(" | "); uart_puts(k[i].test); uart_puts(" | ");
                uart_puts(current_test->failed ? current_test->fail_msg : "-");
                uart_puts("\\n");
                current_test->failed = false;
            }
        }
    extinction("KF sweep done");
}
"""
SW = re.compile(r"#(?![0-9])")         # "#100" is a comment's
tree, what = sys.argv[1], sys.argv[2]
FILES = sorted({f for f, *_ in FAULTS} | {f for f, *_ in ASIDE} | {T})
if what == "tests":
    print(len({f[1] for f in FAULTS} | {t for t, _ in ALSO}), len(FAULTS) + len(ALSO))
    sys.exit(0)
if what == "restore":
    sys.exit(subprocess.call(["git", "-C", tree, "checkout", "-q", "--", *FILES]))
src = {f: open(f"{tree}/{f}").read() for f in FILES}
bad = 0
for i, (f, test, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1 or f'"{test}"' not in src[T] or len(SW.findall(new)) != 1:
        bad = 1
        print(f"{i + 1} {name}: text found {src[f].count(old)} times in {f}")
names = [f[2] for f in FAULTS]
for t, n in ALSO:
    if names.count(n) != 1 or f'"{t}"' not in src[T]:
        bad = 1
        print(f"also: {t}: {n}: the fault is there {names.count(n)} times")
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        bad = 1
        print(f"aside: found {src[f].count(old)} times in {f}: {old[:50]!r}")
if bad or what == "check":
    print("NOT READY" if bad else f"all {len(FAULTS)} found once")
    sys.exit(bad)
for i, (f, _, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1:
        sys.exit(f"{name}: found {src[f].count(old)} times once the others stand")
    src[f] = src[f].replace(old, SW.sub(f"kf({i + 1})", new))
for f in FILES:
    if f != T:
        src[f] = "extern int kf_on;\n__attribute__((weak)) int kf_on;\n#define kf(n) (kf_on == (n))\n#line 1\n" + src[f]
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        sys.exit(f"aside: found {src[f].count(old)} times: {old[:50]!r}")
    src[f] = src[f].replace(old, new)
ROWS = [(t, n, i + 1) for i, (_, t, n, *_) in enumerate(FAULTS)] + [(t, n, names.index(n) + 1) for t, n in ALSO]
order = list(dict.fromkeys(t for t, *_ in ROWS))
decl = "".join(f'static const char kf_t{j}[] = "{n}";\n' for j, n in enumerate(order))
rows = "".join(f'        {{ kf_t{order.index(t)}, "{n}", {on} }},\n' for t, n, on in ROWS)
at = "void test_run_all(void) {\n"
assert src[T].count(at) == 1
src[T] = src[T].replace(at, decl + SWEEP % rows + at + "    kf_sweep();\n")
for f in FILES:
    open(f"{tree}/{f}", "w").write(src[f])
print(len(FAULTS), "planted")
