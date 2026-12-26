// The machine the app starts (docs/MAC-RUNNER.md 4.1): QEMU's command line for our guest. It is the
// machine tools/run-vm.sh builds for THYLACINE_DISPLAY=app, less what only a developer's run has:
// test/machine.py holds the two against each other. The sockets the app and QEMU share are named
// @fd:NAME@, and the helper puts their numbers in (macrunner/qemu-patches, system/main-xpc.c).
use std::path::{Path, PathBuf};

/// What the guest boots from. The two images are written to.
#[derive(Clone, Debug, PartialEq)]
pub struct Guest {
    pub kernel: PathBuf,
    pub ramfs: PathBuf,
    pub pool: PathBuf,
    pub disk: PathBuf,
}

impl Guest {
    /// The files where tools/build.sh leaves them in its build directory, and where a person's own
    /// system has them (install).
    pub fn in_dir(dir: &Path) -> Guest {
        Guest {
            kernel: dir.join("kernel/thylacine.bin"),
            ramfs: dir.join("ramfs.cpio"),
            pool: dir.join("fixtures/pool.img"),
            disk: dir.join("disk.img"),
        }
    }

    /// The same, each of them there, by a path that is good from any directory.
    pub fn of_build(dir: &Path) -> Result<Guest, String> {
        let file = |path: PathBuf| {
            // QEMU is another process with another working directory.
            let full = path
                .canonicalize()
                .map_err(|e| format!("{}: {e}", path.display()))?;
            match full.to_str() {
                Some(_) => Ok(full),
                None => Err(format!("{}: its path is not UTF-8", full.display())),
            }
        };
        let named = Guest::in_dir(dir);
        Ok(Guest {
            kernel: file(named.kernel)?,
            ramfs: file(named.ramfs)?,
            pool: file(named.pool)?,
            disk: file(named.disk)?,
        })
    }
}

#[derive(Clone, Debug)]
pub struct Machine {
    pub guest: Guest,
    pub cpus: u32,
    pub memory_mib: u32,
    /// The Mac's speakers, or a device that plays to nobody.
    pub sound: bool,
    /// A graphics device that draws what the guest's OpenGL says, on the Mac's graphics chip and in
    /// the helper. Without it the guest draws with its processors.
    pub gl: bool,
    /// Where QEMU listens for the line to the Mac, if the guest is to have one. A path and not a
    /// descriptor: that line is mended by connecting again (4.4).
    pub line: Option<PathBuf>,
    /// More words for the guest's boot arguments (a test's).
    pub words: Vec<String>,
}

// A value inside one of QEMU's comma-separated options.
fn value(path: &Path) -> String {
    path.to_string_lossy().replace(',', ",,")
}

// The word that declares a virtio device to the kernel, one for each of them: which transport it is
// on, and what the virtio device ID says it is.
fn declared(device: &str) -> Option<String> {
    let model = device.split(',').next().unwrap_or(device);
    let (kind, bus) = match model.strip_prefix("virtio-")? {
        m if m.ends_with("-device") => (m.trim_end_matches("-device"), ""),
        m => (m.strip_suffix("-pci")?, "pci-"),
    };
    let kind = match kind {
        "keyboard" | "mouse" | "tablet" => "input",
        "gpu-gl" => "gpu",
        other => other,
    };
    Some(format!("thylacine.virtio-{bus}{kind}"))
}

impl Machine {
    /// What it is, whatever its files and its line are called this time.
    pub fn kind(&self) -> String {
        let named = Machine {
            guest: Guest::in_dir(Path::new("")),
            line: self.line.as_ref().map(|_| "line".into()),
            ..self.clone()
        };
        named.argv().join("\n")
    }

    pub fn argv(&self) -> Vec<String> {
        let g = &self.guest;
        let drive = |id: &str, file: &Path| {
            format!(
                "if=none,id={id},format=raw,file={},cache=writeback",
                value(file)
            )
        };
        // The devices, in the order their slots depend on. The pool's disk is the first MMIO device,
        // the tablet comes after the display it is bound to, and the line to the Mac is the last.
        let mut backends = vec![
            ("-drive", drive("pool0", &g.pool)),
            ("-drive", drive("disk0", &g.disk)),
            // The Mac's own services listen for the Mac's programs; the guest's are none of them.
            ("-netdev", "user,id=net0,host-loopback=off".to_string()),
            ("-netdev", "user,id=net1,host-loopback=off".to_string()),
            (
                "-audiodev",
                format!("{},id=snd0", if self.sound { "coreaudio" } else { "none" }),
            ),
        ];
        let mut devices: Vec<String> = [
            "virtio-blk-device,drive=pool0",
            "virtio-blk-device,drive=disk0",
            "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
            // No boot ROM: the guest is not booted over the network, and the helper carries none.
            "virtio-net-pci,netdev=net1,disable-legacy=on,mac=52:54:00:12:34:57,romfile=",
            "virtio-keyboard-device,id=kbd0",
            "virtio-keyboard-pci,id=kbd-pci0,disable-legacy=on",
            if self.gl {
                "virtio-gpu-gl-pci,id=gpu0,disable-legacy=on"
            } else {
                "virtio-gpu-pci,id=gpu0,disable-legacy=on"
            },
            "virtio-tablet-pci,id=tab-pci0,disable-legacy=on,display=gpu0,head=0",
            "virtio-rng-device,id=rng0",
            "virtio-rng-pci,id=rng_pci0",
            "virtio-sound-pci,id=snd-pci0,audiodev=snd0,streams=1,disable-legacy=on",
            "virtio-mouse-pci,id=mouse-pci0,disable-legacy=on",
        ]
        .map(String::from)
        .into();
        if let Some(line) = &self.line {
            backends.push((
                "-chardev",
                format!("socket,id=mac,path={},server=on,wait=off", value(line)),
            ));
            devices.push("virtio-serial-pci,id=mac-pci0,max_ports=2,disable-legacy=on".into());
            devices.push("virtserialport,chardev=mac,name=org.thylacine.mac,nr=1".into());
        }

        // The display is the console, and nothing on the serial port is trusted.
        let mut words = vec!["thylacine.display=gpu".to_string()];
        words.extend(devices.iter().filter_map(|d| declared(d)));
        if self.cpus >= 2 {
            words.push("thylacine.smp".into());
        }
        // Apple's interrupt controller has no ITS, so QEMU gives the machine a v2m frame.
        words.push("thylacine.msi".into());
        words.extend(self.words.iter().cloned());

        let mut args: Vec<String> = [
            "-name",
            "Thylacine",
            "-no-user-config",
            "-nodefaults",
            // Stopped until the guest's display has been told the window's size.
            "-S",
            "-global",
            "virtio-mmio.force-legacy=false",
            "-machine",
            "virt,gic-version=3,accel=hvf",
            "-cpu",
            "host",
        ]
        .map(String::from)
        .into();
        let mut add = |option: &str, value: String| args.extend([option.to_string(), value]);
        add("-smp", self.cpus.to_string());
        add("-m", self.memory_mib.to_string());
        add("-kernel", g.kernel.to_string_lossy().into_owned());
        add("-initrd", g.ramfs.to_string_lossy().into_owned());
        add("-append", words.join(" "));
        for (option, value) in backends {
            add(option, value);
        }
        for device in devices {
            add("-device", device);
        }
        // ANGLE, which is what OpenGL is in the helper, has OpenGL ES and no other.
        let gl = if self.gl { ",gl=es" } else { "" };
        add("-display", format!("dbus,p2p=on,fd=@fd:display@{gl}"));
        for (id, name) in [("con", "console"), ("mon", "monitor")] {
            add("-chardev", format!("socket,id={id},fd=@fd:{name}@"));
        }
        add("-serial", "chardev:con".into());
        add("-object", "monitor-qmp,id=qmp,chardev=mon".into());
        args
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn machine() -> Machine {
        Machine {
            guest: Guest {
                kernel: "/g/kernel".into(),
                ramfs: "/g/ramfs".into(),
                pool: "/g/pool, the first".into(),
                disk: "/g/disk".into(),
            },
            cpus: 4,
            memory_mib: 2048,
            sound: false,
            gl: false,
            line: Some("/t/line".into()),
            words: vec![],
        }
    }

    fn of<'a>(args: &'a [String], option: &str) -> Vec<&'a str> {
        args.windows(2)
            .filter(|w| w[0] == option)
            .map(|w| w[1].as_str())
            .collect()
    }

    #[test]
    fn every_virtio_device_is_declared_once_and_nothing_else_is() {
        let args = machine().argv();
        let append = of(&args, "-append")[0];
        let words: Vec<&str> = append
            .split(' ')
            .filter(|w| w.starts_with("thylacine.virtio-"))
            .collect();
        let devices = of(&args, "-device");
        // One device is no virtio device: the port on the console function.
        assert_eq!(words.len(), devices.len() - 1);
        let count = |w: &str| words.iter().filter(|x| **x == w).count();
        assert_eq!(count("thylacine.virtio-blk"), 2);
        assert_eq!(count("thylacine.virtio-input"), 1);
        assert_eq!(count("thylacine.virtio-pci-input"), 3);
        assert_eq!(count("thylacine.virtio-pci-gpu"), 1);
        assert_eq!(count("thylacine.virtio-pci-serial"), 1);
        assert_eq!(declared("virtserialport,chardev=mac"), None);
    }

    #[test]
    fn a_machine_that_draws_by_opengl_differs_in_its_graphics_device_and_its_display() {
        let mut m = machine();
        let plain = m.argv();
        m.gl = true;
        let gl = m.argv();
        assert_eq!(of(&plain, "-append"), of(&gl, "-append"));
        let changed: Vec<(&String, &String)> =
            plain.iter().zip(&gl).filter(|(a, b)| a != b).collect();
        assert_eq!(plain.len(), gl.len());
        assert_eq!(changed.len(), 2, "{changed:?}");
        assert_eq!(changed[0].1, "virtio-gpu-gl-pci,id=gpu0,disable-legacy=on");
        assert_eq!(changed[1].1, "dbus,p2p=on,fd=@fd:display@,gl=es");
    }

    #[test]
    fn a_comma_in_a_path_stays_in_the_path() {
        let args = machine().argv();
        assert!(of(&args, "-drive")[0].contains("file=/g/pool,, the first,cache="));
        // Not inside an option: the path as it is.
        assert_eq!(of(&args, "-kernel"), ["/g/kernel"]);
    }

    #[test]
    fn the_serial_port_is_given_no_trust_and_the_machine_waits() {
        let mut m = machine();
        let args = m.argv();
        assert!(!of(&args, "-append")[0].contains("serial-sak"));
        assert!(args.iter().any(|a| a == "-S"));
        // A line that is not wanted is no device.
        m.line = None;
        assert!(!m.argv().iter().any(|a| a.contains("mac-pci0")));
        m.cpus = 1;
        assert!(!of(&m.argv(), "-append")[0].contains("thylacine.smp"));
    }

    #[test]
    fn a_machine_is_of_the_same_kind_wherever_its_files_are() {
        let kind = machine().kind();
        let mut m = machine();
        m.guest = Guest::in_dir(Path::new("/another"));
        m.line = Some("/t/another".into());
        assert_ne!(m.argv(), machine().argv(), "premise");
        assert_eq!(m.kind(), kind);
        let other = |change: fn(&mut Machine)| {
            let mut m = machine();
            change(&mut m);
            assert_ne!(m.kind(), kind);
        };
        other(|m| m.cpus = 2);
        other(|m| m.memory_mib = 4096);
        other(|m| m.sound = true);
        other(|m| m.gl = true);
        other(|m| m.line = None);
        other(|m| m.words.push("a.word".into()));
    }

    #[test]
    fn every_socket_is_named_once() {
        let args = machine().argv().join("\n");
        for name in ["display", "console", "monitor"] {
            assert_eq!(args.matches(&format!("@fd:{name}@")).count(), 1, "{name}");
        }
        assert_eq!(args.matches("@fd:").count(), 3);
    }
}
