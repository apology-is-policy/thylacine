//! Card-only discovery for BOARD-STORAGE-DESIGN §§4, 6–8.
//! The regular DTB source sees only root nodes and decodes untranslated
//! 2/2 registers. Never feed an EMMC2 child to that decoder. This path
//! accepts just the CM4's one-level 2/1 simple bus and one range.
//! The only launch authority is resolve() over that translated node.

extern crate alloc;

use self::alloc::{format, string::String, vec, vec::Vec};
use libdriver::{resolve, BoundResources, DeviceNode, Manifest, NodeResources};

pub(super) const QEMU_OWNER: &str = "/chosen/thylacine,qemu-owner";

pub(super) fn owner_fixture(t: &impl Tree) -> Result<bool> {
    Ok(t.prop(QEMU_OWNER)?.is_some() || t.prop("/chosen/thylacine,owner-scenario")?.is_some())
}

pub(super) const QEMU_READ: &str = "/chosen/thylacine,qemu-read";
pub const COMPAT: &str = "brcm,bcm2711-emmc2";
pub(super) const MANIFEST: &str = r#"
driver "cardfs" {
    abi = 1
    binds = ["brcm,bcm2711-emmc2"]
    needs {
        mmio = "node:reg"
        irq = "none"
        dma = "none"
    }
    serves = "/srv/card"
    lifecycle = persistent
    restart = never
}
"#;

// This is an internal service identity, never a match in the discovery
// database. Only a selected card boot without a live power key can use it.
// The empty allowance confines it to a leaf even without CAP_HW_CREATE.
pub use libdriver::manifest::SHUTDOWN_KEEPER as SHUTDOWN;

pub fn shutdown() -> Result<(Manifest, BoundResources)> {
    // The node, manifest and driver's probe share the same identity.
    // Only constants go into the manifest, never device-tree data.
    let text = format!(
        r#"
driver "power-key" {{
    abi = 1
    binds = ["{SHUTDOWN}"]
    needs {{
        mmio = "none"
        irq = "none"
        dma = "none"
    }}
    serves = "{none}"
    lifecycle = persistent
    restart = always
    caps = ["power", "tcb-dial"]
}}
"#,
        none = libdriver::manifest::SERVES_NONE,
    );
    let m = Manifest::parse(&text).map_err(|_| "bad shutdown manifest")?;
    let node = DeviceNode::from_compatible(
        "card shutdown",
        NodeResources {
            compatible: vec![SHUTDOWN.into()],
            ..NodeResources::default()
        },
    );
    let grant = resolve(&m, &node, 0).map_err(|_| "cannot resolve shutdown grant")?;
    Ok((m, grant))
}

pub type Result<T> = core::result::Result<T, &'static str>;

// Only bootargs can contain a long command line unrelated to storage.
// Keep the tight bound for all the fixed-size hardware descriptions.
pub fn property_limit(path: &str) -> usize {
    if path == "/chosen/bootargs" {
        64 * 1024
    } else {
        4096
    }
}

// Print only fixed or component-checked paths and a bounded hex prefix.
// Device tree bytes can contain control characters. Keep up to four
// SoC translation rows. A bad last row can invalidate the first one.
pub(super) fn mismatch(path: &str, raw: &[u8]) {
    let limit = if path == "/soc/ranges" { 64 } else { 32 };
    say!(
        "warden: /hw{} has {} bytes, starts {:02x?}",
        path,
        raw.len(),
        &raw[..raw.len().min(limit)]
    );
}

pub trait Tree {
    /// Paths are absolute within devhw. None means only a missing property.
    fn prop(&self, path: &str) -> Result<Option<Vec<u8>>>;
    fn dirs(&self, path: &str) -> Result<Vec<String>>;

    fn required(&self, path: &str) -> Result<Vec<u8>> {
        match self.prop(path) {
            Ok(Some(bytes)) => Ok(bytes),
            Ok(None) => {
                say!("warden: missing /hw{}", path);
                Err("missing device tree property")
            }
            Err(why) => {
                say!("warden: cannot read /hw{}", path);
                Err(why)
            }
        }
    }

    // Keep the bytes when a required node is disabled. Optional
    // siblings may be skipped without printing their properties.
    fn rejected_status(&self, node: &str) -> Result<Option<Vec<u8>>> {
        let path = format!("{node}/status");
        Ok(self
            .prop(&path)
            .inspect_err(|_| say!("warden: cannot read /hw{}", path))?
            .filter(|s| !matches!(s.as_slice(), b"okay\0" | b"ok\0")))
    }

    fn widths(&self, node: &str) -> Result<()> {
        let path = format!("{node}/#address-cells");
        let raw = self.required(&path)?;
        if raw != 2u32.to_be_bytes() {
            mismatch(&path, &raw);
            return Err("unsupported address or size cells");
        }
        let path = format!("{node}/#size-cells");
        let raw = self.required(&path)?;
        if raw != 1u32.to_be_bytes() {
            mismatch(&path, &raw);
            return Err("unsupported address or size cells");
        }
        Ok(())
    }
}

pub struct Plan {
    pub driver: Manifest,
    pub grant: BoundResources,
    pub words: [String; 2],
}

// Only the agreed pair selects card storage. Reject mixed or duplicate
// assignments before spawning any driver. Numeric slots remain joey's.
pub(super) fn selected(raw: &[u8]) -> Result<bool> {
    let line = raw.strip_suffix(&[0]).unwrap_or(raw);
    let mut system = None;
    let mut pool = None;
    let mut duplicate = false;
    let mut card = false;
    for word in line.split(|c| c.is_ascii_whitespace() || *c == 0) {
        let (slot, value) = if let Some(v) = word.strip_prefix(b"thylacine.system-disk=") {
            (&mut system, v)
        } else if let Some(v) = word.strip_prefix(b"thylacine.pool-disk=") {
            (&mut pool, v)
        } else {
            continue;
        };
        duplicate |= slot.replace(value).is_some();
        card |= value.starts_with(b"card");
    }
    if !card {
        return Ok(false);
    }
    if duplicate
        || line.contains(&0)
        || system != Some(&b"card/2"[..])
        || pool != Some(&b"card/3"[..])
    {
        return Err("expected exactly system-disk=card/2 and pool-disk=card/3");
    }
    Ok(true)
}

// No truncation, partial entries or multiple translations. Require the
// entire page the kernel will grant to fit within the bus translation.
// The descriptor carries 256 bytes. to_allowance covers its one 4 KiB page.
fn translate(range: &[u8], reg: &[u8]) -> Result<(u64, u64)> {
    const BAD: &str = "invalid EMMC2 register window or bus range";
    if range.len() != 20 || reg.len() != 12 {
        return Err(BAD);
    }
    let child = u64::from_be_bytes(range[..8].try_into().unwrap());
    let parent = u64::from_be_bytes(range[8..16].try_into().unwrap());
    let span = u32::from_be_bytes(range[16..].try_into().unwrap()) as u64;
    let at = u64::from_be_bytes(reg[..8].try_into().unwrap());
    let size = u32::from_be_bytes(reg[8..].try_into().unwrap()) as u64;
    let end = child.checked_add(span).ok_or(BAD)?;
    parent.checked_add(span).ok_or(BAD)?;
    if size != 0x100 || at < child || at.checked_add(4096).ok_or(BAD)? > end {
        return Err(BAD);
    }
    let cpu = parent + (at - child);
    if cpu & 4095 != 0 {
        return Err(BAD);
    }
    Ok((cpu, size))
}

pub(super) fn component(name: &str) -> Result<()> {
    if name.is_empty()
        || name == "."
        || name == ".."
        || !name
            .bytes()
            .all(|c| c.is_ascii_alphanumeric() || b",._+-@".contains(&c))
    {
        return Err("bad device tree component");
    }
    Ok(())
}

pub(super) fn board(t: &impl Tree) -> Result<()> {
    let root = t.required("/compatible")?;
    if !root
        .split(|&v| v == 0)
        .any(|s| s == b"raspberrypi,4-compute-module")
        || !root.split(|&v| v == 0).any(|s| s == b"brcm,bcm2711")
        || root.last() != Some(&0)
    {
        mismatch("/compatible", &root);
        return Err("expected an enabled BCM2711 CM4");
    }
    if let Some(raw) = t.rejected_status("")? {
        mismatch("/status", &raw);
        return Err("expected an enabled BCM2711 CM4");
    }
    t.widths("")
}

pub(super) fn discover(t: &impl Tree, expected_base: Option<u64>) -> Result<DeviceNode> {
    board(t)?;
    let mut host = None;
    for parent in t.dirs("")? {
        if !matches!(parent.split('@').next(), Some("emmc2bus" | "emmc2-bus")) {
            continue;
        }
        component(&parent)?;
        let bus = format!("/{parent}");
        if t.rejected_status(&bus)?.is_some() {
            continue;
        }
        let compat = t.required(&format!("{bus}/compatible"))?;
        if compat != b"simple-bus\0" {
            mismatch(&format!("{bus}/compatible"), &compat);
            return Err("expected an EMMC2 simple bus");
        }
        t.widths(&bus)?;
        let ranges = t.required(&format!("{bus}/ranges"))?;
        for child in t.dirs(&bus)? {
            component(&child)?;
            let path = format!("{bus}/{child}");
            if t.rejected_status(&path)?.is_some() {
                continue;
            }
            if t.prop(&format!("{path}/compatible"))?.as_deref() != Some(b"brcm,bcm2711-emmc2\0") {
                continue;
            }
            if host.is_some() {
                return Err("multiple enabled EMMC2 hosts");
            }
            // Check the physical slot while both input properties are
            // still available. Never re-open a path for diagnostics.
            let reg = t.required(&format!("{path}/reg"))?;
            let window = translate(&ranges, &reg)
                .and_then(|window| {
                    if expected_base.is_some_and(|base| base != window.0) {
                        return Err("wrong CM4 slot");
                    }
                    Ok(window)
                })
                .inspect_err(|_| {
                    mismatch(&format!("{bus}/ranges"), &ranges);
                    mismatch(&format!("{path}/reg"), &reg);
                })?;
            host = Some((path, window));
        }
    }
    let (path, window) = host.ok_or("no enabled EMMC2 host")?;
    // Compare the alias as bytes. Never use an alias as a path to open.
    let alias = t.required("/aliases/mmc0")?;
    if alias != format!("{path}\0").as_bytes() {
        mismatch("/aliases/mmc0", &alias);
        return Err("mmc0 does not identify this controller");
    }
    Ok(DeviceNode::from_compatible(
        &path,
        NodeResources {
            compatible: vec![COMPAT.into()],
            reg: vec![window],
            ..NodeResources::default()
        },
    ))
}

/// The example executable alone supplies a clock. Neither a DT marker
/// nor a command-line option can enable the fixture on the normal binary.
pub fn plan(t: &impl Tree, qemu_hz: Option<u32>) -> Result<Option<Plan>> {
    if t.prop(QEMU_READ)?.is_some() || owner_fixture(t)? {
        return Err("wrong image for the read rehearsal");
    }
    let args = t.prop("/chosen/bootargs")?.unwrap_or_default();
    if !selected(&args)? {
        return if qemu_hz.is_some() {
            Err("QEMU card fixture needs both disk words")
        } else {
            Ok(None)
        };
    }
    let hz = qemu_hz.ok_or("no trusted board clock and signalling provider")?;
    if t.required("/chosen/thylacine,qemu-card")? != b"" {
        return Err("invalid QEMU card fixture marker");
    }
    let node = discover(t, None)?;
    let driver = Manifest::parse(MANIFEST).map_err(|_| "bad cardfs manifest")?;
    let grant = resolve(&driver, &node, 0).map_err(|_| "cannot resolve cardfs grant")?;
    Ok(Some(Plan {
        driver,
        grant,
        words: [format!("emmc2-hz={hz}-{hz}"), "emmc2-io-mv=3300".into()],
    }))
}
