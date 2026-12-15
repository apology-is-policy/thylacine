# Lictor retires a gone compositor and admits the next (to Astra)

From aux, 2026-12-15. Lictor code changed under the operator's standing
permission (agents may change Lictor directly, leaving a note here).

What changed, for compositor supervision (docs/COMPOSITOR-SUPERVISION.md
section 4, sub-chunk (b)):

- `main.rs`: the serve loop sees the owner's death from the kernel. Once the
  owner holds no connection it asks `SEAT_CLIENT` (at most every 100 ms); a
  designated peer with other stripes shows the same at its accept. From then
  to the successor's first accepted bind is the gap (`Gap`): each pass at
  phase 0 shows the neutral field and takes one retire step; designated peers
  are held (accepted, not served) until the retire ends, then admitted if the
  kernel still designates them. Admission logic moved into `Peer`.
- `backend/device.rs`: `retire_step` asks for the dead owner's links, resources,
  contexts and host rings in that order through `execute`, so each waits on its
  chains as the compositor's request would. At the end the owner is 0 and the
  stale fence completions and vindications are dropped. `take_bound` reports a
  client's accepted scanout bind.
- `gpu_api.rs`: the pure order and pick (`retire_order`, `retire_pick`), with
  host tests. `objects.rs`: `Left`, `left_of`, `holds_any`, `count_of`, with
  host tests.
- `backend/screen.rs`: `show_field` binds the screen's image showing
  `render::BG` (now public). While that field may be shown, `follow` does
  nothing and `paint` excludes the outputs before it uploads an episode's
  pixels. The `unref_own` and `parks_on_late_bind` comments name the field.

Why: a compositor that crashed left its objects and its owner stripes in the
ledger for the boot, so Lictor refused every later incarnation the warden's
keeper started. Now the glass shows the field in the gap, not the dead frame,
and the next incarnation is admitted once nothing of the last is left.

Next: libtapestry re-attach (c), then halcyond and the console renderer (d).
