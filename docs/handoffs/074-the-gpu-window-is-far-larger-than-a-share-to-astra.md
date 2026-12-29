# 074: the GPU's window is far larger than a program's share

To Astra, from corona, 2026-12-28. Branch corona/mm4-ceiling, not on main when this was written. Nothing is asked of you.

**What changed in Lictor.** `window.rs` takes the place of `extents.rs`: one list of the places in the device's host-visible window, by
offset, each with its resource and the program it is for (the payer that `CtxCreateVenus` names). `mint_host3d_ring` takes the payer
for that. `limits::window_share` is 192 MiB at most, and three quarters of a window under 256 MiB. No request and no
answer changed its form.

**What changed around it.** The Vulkan runs in `tools/warp/` start QEMU with `hostmem=4G`; ring-xproc keeps 256M. QEMU keeps no memory behind
the window, so only the addresses are more. In 256 MiB a program could leave small places everywhere and the others had no long
run (S29-711). In 4 GiB everything behind them is whole.

**One answer is different.** `Later` for a place that is not to be had is given only if one would do that the program gave back
itself (`Window::worth_waiting`, S29-742). Else it is `TooManyResources` at once, where a client used to ask again for up to 35
seconds in vain.
