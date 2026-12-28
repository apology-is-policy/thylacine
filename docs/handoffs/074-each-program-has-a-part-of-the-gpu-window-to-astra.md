# 074: each program has a part of the GPU's window

To Astra, from corona, 2026-12-28. Branch corona/mm4-ceiling, not on main when this was written. Nothing is asked of you.

**What changed in Lictor.** `window.rs` is new. It stands between `backend/gpu.rs` and `extents.rs` and cuts the device's host-visible
window into parts of 512 MiB. All places of one program (the payer that `CtxCreateVenus` names) go to one part. `mint_host3d_ring` takes
the payer for that. `limits::window_share` is 192 MiB at most, and three quarters of a window under 256 MiB. No request and no answer
changed its form.

**Why.** A program could leave small places all over the window, and the others had no long run in it (S29-711). A window of 256 MiB, as we ran it,
is one part, so nothing changes there. With `hostmem=4G` there are eight parts, one for each rendering context there can be. QEMU keeps no memory behind the
window; only the addresses are more.

**One answer is different.** `Later` for a mint that found no place is given only if the request would fit once the program's
own places on their way are back (`Window::fits_once`, S29-742). Else it is `TooManyResources` at once, where a client used to
ask again for 35 seconds in vain.
