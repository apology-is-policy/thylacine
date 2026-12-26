//! With the feature `pouch`: the C library's own socket calls, compiled for this machine
//! from the patched musl tree that POUCH_MUSL names.
use std::path::Path;
use std::process::Command;

const FILES: &[&str] = &[
    "fcntl/_pouch_fs",
    "fcntl/fcntl",
    "internal/syscall_ret",
    "misc/ioctl",
    "network/_pouch_dgram",
    "network/_pouch_net",
    "network/_pouch_pair",
    "network/_pouch_pair_msg",
    "network/_pouch_stream",
    "network/_pouch_unix",
    "network/accept",
    "network/accept4",
    "network/bind",
    "network/connect",
    "network/freeaddrinfo",
    "network/getaddrinfo",
    "network/getnameinfo",
    "network/getpeername",
    "network/getsockname",
    "network/getsockopt",
    "network/inet_aton",
    "network/inet_ntop",
    "network/inet_pton",
    "network/listen",
    "network/lookup_ipliteral",
    "network/lookup_name",
    "network/lookup_serv",
    "network/recv",
    "network/recvfrom",
    "network/recvmmsg",
    "network/recvmsg",
    "network/res_msend",
    "network/send",
    "network/sendmmsg",
    "network/sendmsg",
    "network/sendto",
    "network/setsockopt",
    "network/shutdown",
    "network/socket",
    "network/socketpair",
    "select/__pouch_fdset_oob",
    "select/poll",
    "select/select",
    "stat/fstat",
    "stat/fstatat",
    "stat/stat",
    "unistd/_pouch_iov",
    "unistd/lseek",
    "unistd/pread",
    "unistd/pwrite",
    "unistd/read",
    "unistd/readv",
    "unistd/write",
    "unistd/writev",
];

fn run(c: &mut Command) {
    let r = c.status().unwrap_or_else(|e| panic!("{c:?}: {e}"));
    assert!(r.success(), "{c:?}: {r}");
}

fn main() {
    println!("cargo:rerun-if-changed=pouch");
    println!("cargo:rerun-if-changed=../pouch-net.c");
    println!("cargo:rerun-if-changed=../pouch-vector.h");
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-env-changed=POUCH_MUSL");
    if std::env::var_os("CARGO_FEATURE_POUCH").is_none() {
        return;
    }
    let musl = std::env::var("POUCH_MUSL").expect("POUCH_MUSL names no patched musl tree");
    println!("cargo:rerun-if-changed={musl}/src");
    let out = std::env::var("OUT_DIR").unwrap();
    let cc = std::env::var("CC").unwrap_or("cc".into());
    let bits = format!("{out}/include/bits");
    std::fs::create_dir_all(&bits).unwrap();
    // As musl's own Makefile makes them.
    run(Command::new("sh").arg("-ec").arg(format!(
        "cd '{musl}'; a=arch/aarch64/bits
         sed -f tools/mkalltypes.sed $a/alltypes.h.in include/alltypes.h.in > '{bits}/alltypes.h'
         cp $a/syscall.h.in '{bits}/syscall.h'
         sed -n -e 's/__NR_/SYS_/p' < $a/syscall.h.in >> '{bits}/syscall.h'"
    )));
    let mut objects = Vec::new();
    let mut kids = Vec::new();
    let sources = FILES.iter().map(|f| format!("{musl}/src/{f}.c"));
    for src in sources.chain(["../pouch-net.c".into()]) {
        let name = Path::new(&src).file_stem().unwrap().to_str().unwrap();
        let obj = format!("{out}/{name}.o");
        let mut c = Command::new(&cc);
        // rustc's linker line has no library with the outlined atomics
        if cfg!(all(target_os = "linux", target_arch = "aarch64")) { c.arg("-mno-outline-atomics"); }
        c.args([
            "-std=gnu11",
            "-ffreestanding",
            "-nostdinc",
            "-O1",
            "-g",
            "-w",
            "-fPIC",
            "-fexceptions",
            // What nobody set is never zero by chance.
            "-ftrivial-auto-var-init=pattern",
        ])
        .args([
            "-Werror=implicit-function-declaration",
            "-Werror=int-conversion",
        ])
        .args(["-Werror=incompatible-pointer-types", "-D_XOPEN_SOURCE=700"])
        .args(["-include", "pouch/names.h", "-Ipouch"]);
        for i in [
            "arch/aarch64",
            "arch/generic",
            "src/include",
            "src/internal",
            "src/network",
        ] {
            c.arg(format!("-I{musl}/{i}"));
        }
        c.arg(format!("-I{out}/include"))
            .arg(format!("-I{musl}/include"))
            .args(["-c", "-o", &obj, &src]);
        kids.push((src, c.spawn().unwrap()));
        objects.push(obj);
    }
    for (src, mut k) in kids {
        assert!(k.wait().unwrap().success(), "{src} does not compile");
    }
    for o in objects {
        println!("cargo:rustc-link-arg={o}");
    }
}
