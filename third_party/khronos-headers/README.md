# khronos-headers -- Khronos' public EGL and GLES headers

`tools/build.sh webkit` compiles the browser engine against these and builds, from the same
files, an EGL that has no display and a GLES that ends the program (`build_nogl`,
`usr/ports/webkit/nogl/mknogl.py`): the port paints on the CPU.

They are byte for byte the `include/` files of libglvnd 1.7.1 (tag `v1.7.1`, commit
`cb80b23fd3d85c25c3d9c026b9828093d8e7fb27`). Until 2026-12-26 they were unpacked from the archive
that GitLab makes of that tag. It is made on demand: that day its top directory got another name,
and with it the archive got another checksum over the same files. libglvnd publishes no other.

- `EGL/`: `egl.h`, `eglext.h`, `eglplatform.h`
- `GLES2/`: `gl2.h`, `gl2ext.h`, `gl2platform.h`
- `GLES3/`: `gl3.h`, `gl31.h`, `gl32.h`, `gl3ext.h`, `gl3platform.h`
- `KHR/khrplatform.h`

The licences stand in the files (`gl3ext.h` has nothing but an include guard and a comment). Do not edit them; for a newer set copy the directories of a newer
tag and write its commit here.
