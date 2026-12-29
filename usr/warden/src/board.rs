//! Only the two private RAM experiments of BOARD-STORAGE-DESIGN §11.
//! Neither calls the ordinary discovery loop. The other occupants of
//! the mailbox page (including VCHIQ and USB) must never be granted it,
//! even before the owner starts or after it exits.
use super::card::{self, Result, Tree};
use alloc::{format, string::String, vec, vec::Vec};
use libdriver::{resolve, BoundResources, DeviceNode, Manifest, NodeResources};

const OWNER: &str = r#"
driver "board-owner" {
    abi = 1
    binds = ["brcm,bcm2835-mbox"]
    needs {
        mmio = "node:reg"
        irq = "none"
        dma = "pool: 4096"
    }
    serves = "none"
    lifecycle = persistent
    restart = never
}
"#;

pub(super) struct Binding {
    pub driver: Manifest,
    pub grant: BoundResources,
}

fn bind(manifest: &str, node: &DeviceNode) -> Result<Binding> {
    let driver = Manifest::parse(manifest).map_err(|_| "bad board manifest")?;
    let grant = resolve(&driver, node, 0).map_err(|_| "cannot narrow board grant")?;
    Ok(Binding { driver, grant })
}

// Print only fixed or component-checked paths and a bounded hex prefix.
// Device tree bytes can contain control characters. The largest expected
// cell vector is the eight-word DMA translation.
fn mismatch(path: &str, raw: &[u8]) {
    say!(
        "warden: /hw{} has {} bytes, starts {:02x?}",
        path,
        raw.len(),
        &raw[..raw.len().min(32)]
    );
}

fn provider_node(t: &impl Tree, node: &str, compat: &[u8]) -> Result<()> {
    if !t.enabled(node)? {
        say!("warden: disabled /hw{}/status", node);
        return Err("disabled CM4 provider");
    }
    let path = format!("{node}/compatible");
    let raw = t.required(&path)?;
    if raw != compat {
        mismatch(&path, &raw);
        return Err("wrong CM4 provider");
    }
    Ok(())
}

fn cells(t: &impl Tree, path: &str, expected: &[u32]) -> Result<()> {
    let raw = t.required(path)?;
    if raw.len() != expected.len() * 4
        || !raw
            .chunks_exact(4)
            .zip(expected)
            .all(|(a, b)| a == b.to_be_bytes())
    {
        mismatch(path, &raw);
        return Err("wrong CM4 provider cells");
    }
    Ok(())
}

// A phandle is local to this tree. Resolve every referenced provider
// unambiguously, including against duplicate definitions outside /soc.
// Bound both work and memory. Never open a path taken from a property.
struct Links(Vec<(u32, String)>);

impl Links {
    fn read(t: &impl Tree) -> Result<Self> {
        let mut todo = vec![String::new()];
        let mut links = Vec::new();
        let mut nodes = 1;
        while let Some(path) = todo.pop() {
            let a = t.prop(&format!("{path}/phandle"))?;
            let b = t.prop(&format!("{path}/linux,phandle"))?;
            if a.is_some() && b.is_some() && a != b {
                say!("warden: conflicting phandles at /hw{}", path);
                return Err("conflicting phandles");
            }
            if let Some(raw) = a.or(b) {
                let id = u32::from_be_bytes(raw.try_into().map_err(|_| {
                    say!("warden: bad phandle at /hw{}", path);
                    "bad phandle"
                })?);
                if id == 0 || id == u32::MAX {
                    say!("warden: reserved phandle at /hw{}", path);
                    return Err("reserved phandle");
                }
                links.push((id, path.clone()));
            }
            for name in t.dirs(&path)? {
                card::component(&name)?;
                nodes += 1;
                if nodes > 2048 || path.len() + 1 + name.len() > 255 {
                    return Err("CM4 provider tree too large");
                }
                todo.push(format!("{path}/{name}"));
            }
        }
        links.sort_unstable_by_key(|e| e.0);
        if let Some(pair) = links.windows(2).find(|p| p[0].0 == p[1].0) {
            say!(
                "warden: duplicate phandle at /hw{} and /hw{}",
                pair[0].1,
                pair[1].1
            );
            return Err("ambiguous CM4 provider");
        }
        Ok(Self(links))
    }

    fn id(&self, t: &impl Tree, node: &str, compat: &[u8]) -> Result<u32> {
        provider_node(t, node, compat)?;
        self.0
            .iter()
            .find(|e| e.1 == node)
            .map(|e| e.0)
            .ok_or_else(|| {
                say!("warden: no phandle for /hw{}", node);
                "no CM4 provider phandle"
            })
    }
}

// /soc is 1/1 below a two-address-cell root. Translate the entire
// enclosing page. A partial overlap or a second translation is unsafe.
fn property_window(t: &impl Tree) -> Result<(u64, u64)> {
    let reg = t.required("/soc/mailbox@7e00b880/reg")?;
    if reg.len() != 8 {
        mismatch("/soc/mailbox@7e00b880/reg", &reg);
        return Err("bad mailbox register tuple");
    }
    let at = u32::from_be_bytes(reg[..4].try_into().unwrap()) as u64;
    let size = u32::from_be_bytes(reg[4..].try_into().unwrap()) as u64;
    if (at, size) != (0x7e00b880, 0x40) {
        mismatch("/soc/mailbox@7e00b880/reg", &reg);
        return Err("wrong mailbox registers");
    }
    let page = at & !4095;
    let raw = t.required("/soc/ranges")?;
    let mut found = None;
    const BAD: &str = "bad mailbox translation in /hw/soc/ranges";
    if raw.len() % 16 != 0 {
        return Err(BAD);
    }
    for tuple in raw.chunks_exact(16) {
        let bus = u32::from_be_bytes(tuple[..4].try_into().unwrap()) as u64;
        let cpu = u64::from_be_bytes(tuple[4..12].try_into().unwrap());
        let len = u32::from_be_bytes(tuple[12..].try_into().unwrap()) as u64;
        if len == 0 || bus + len > 1 << 32 || cpu.checked_add(len).is_none() {
            return Err(BAD);
        }
        if bus < page + 4096 && page < bus + len {
            if found.is_some() || page < bus || page + 4096 > bus + len {
                return Err(BAD);
            }
            found = Some(cpu + (at - bus));
        }
    }
    let base = found.ok_or(BAD)?;
    if base != 0xfe00b880 {
        return Err(BAD);
    }
    Ok((base, size))
}

fn slot(t: &impl Tree, links: &Links) -> Result<Binding> {
    let host = card::discover(t)?;
    if host.resources.reg != [(u64::from(emc1::CONTROLLER), 0x100)] {
        say!("warden: check /hw{}/reg and its bus ranges", host.label);
        return Err("wrong CM4 slot");
    }
    let clock = links.id(t, "/soc/cprman@7e101000", b"brcm,bcm2711-cprman\0")?;
    cells(t, "/soc/cprman@7e101000/reg", &[0x7e101000, 0x2000])?;
    cells(t, "/soc/cprman@7e101000/#clock-cells", &[1])?;
    cells(t, &format!("{}/clocks", host.label), &[clock, 51])?;
    let gpio = links.id(t, "/soc/firmware/gpio", b"raspberrypi,firmware-gpio\0")?;
    cells(t, "/soc/firmware/gpio/#gpio-cells", &[2])?;
    let selector = links.id(t, "/sd_io_1v8_reg", b"regulator-gpio\0")?;
    let supply = links.id(t, "/sd_vcc_reg", b"regulator-fixed\0")?;
    cells(t, &format!("{}/vqmmc-supply", host.label), &[selector])?;
    cells(t, &format!("{}/vmmc-supply", host.label), &[supply])?;
    cells(t, "/sd_io_1v8_reg/gpios", &[gpio, 4, 0])?;
    cells(t, "/sd_io_1v8_reg/states", &[1800000, 1, 3300000, 0])?;
    cells(t, "/sd_io_1v8_reg/regulator-min-microvolt", &[1800000])?;
    cells(t, "/sd_io_1v8_reg/regulator-max-microvolt", &[3300000])?;
    cells(t, "/sd_io_1v8_reg/regulator-settling-time-us", &[5000])?;
    cells(t, "/sd_vcc_reg/gpio", &[gpio, 6, 0])?;
    cells(t, "/sd_vcc_reg/enable-active-high", &[])?;
    for prop in ["regulator-min-microvolt", "regulator-max-microvolt"] {
        cells(t, &format!("/sd_vcc_reg/{prop}"), &[3300000])?;
    }
    bind(card::MANIFEST, &host)
}

fn ram(t: &impl Tree) -> Result<()> {
    if card::selected(&t.prop("/chosen/bootargs")?.unwrap_or_default())?
        || t.prop("/chosen/thylacine,qemu-card")?.is_some()
    {
        return Err("board tests require a RAM system");
    }
    card::board(t)
}

/// Resolve both grants before the first spawn. The diagnostic has no
/// card binding, even if a controller is described and would validate.
fn provider(t: &impl Tree) -> Result<(Binding, Links)> {
    ram(t)?;
    if t.prop(card::QEMU_READ)?.is_some() || card::owner_fixture(t)? {
        return Err("emulator marker in a physical image");
    }
    provider_node(t, "/soc", b"simple-bus\0")?;
    provider_node(
        t,
        "/soc/firmware",
        b"raspberrypi,bcm2835-firmware\0simple-mfd\0",
    )?;
    cells(t, "/soc/#address-cells", &[1])?;
    cells(t, "/soc/#size-cells", &[1])?;
    // The owner uses only the low RAM alias. Accept the measured layout
    // including the second peripheral range, never a CPU address as DMA.
    cells(
        t,
        "/soc/dma-ranges",
        &[
            0xc0000000, 0, 0, 0x40000000, 0x7c000000, 0, 0xfc000000, 0x03800000,
        ],
    )?;
    let links = Links::read(t)?;
    let path = "/soc/mailbox@7e00b880";
    let mbox = links.id(t, path, b"brcm,bcm2835-mbox\0")?;
    cells(t, "/soc/mailbox@7e00b880/#mbox-cells", &[0])?;
    cells(t, "/soc/firmware/mboxes", &[mbox])?;
    let node = DeviceNode::from_compatible(
        path,
        NodeResources {
            compatible: vec!["brcm,bcm2835-mbox".into()],
            reg: vec![property_window(t)?],
            ..NodeResources::default()
        },
    );
    let owner = bind(OWNER, &node)?;
    Ok((owner, links))
}

pub(super) fn diagnostic(t: &impl Tree) -> Result<Binding> {
    Ok(provider(t)?.0)
}

pub(super) fn comparison(t: &impl Tree) -> Result<(Binding, Binding)> {
    let (owner, links) = provider(t)?;
    Ok((owner, slot(t, &links)?))
}

/// Only the qemu-read entry reaches this path. No mailbox binding or
/// fallback from a failed physical probe. The marker is a mix-up guard,
/// not evidence of which machine booted the image.
pub(super) fn rehearsal(t: &impl Tree) -> Result<Binding> {
    ram(t)?;
    if t.required(card::QEMU_READ)? != b"" || card::owner_fixture(t)? {
        return Err("bad read rehearsal marker");
    }
    slot(t, &Links::read(t)?)
}

/// Only the qemu-owner-read example uses this manifest. Its owner reads
/// the scenario itself. Even a tree with a real mailbox gets no grant
/// for that page here. Keep the actual slot checks and record validation.
pub(super) fn owner_rehearsal(t: &impl Tree) -> Result<(Binding, Binding)> {
    ram(t)?;
    if t.required(card::QEMU_OWNER)? != b"" || t.prop(card::QEMU_READ)?.is_some() {
        return Err("bad owner rehearsal marker");
    }
    let manifest = r#"
driver "board-owner" {
    abi = 1
    binds = ["thylacine,qemu-owner"]
    needs {
        mmio = "none"
        irq = "none"
        dma = "none"
    }
    serves = "none"
    lifecycle = persistent
    restart = never
}
"#;
    let node = DeviceNode::from_compatible(
        "owner rehearsal",
        NodeResources {
            compatible: vec!["thylacine,qemu-owner".into()],
            ..NodeResources::default()
        },
    );
    let owner = bind(manifest, &node)?;
    Ok((owner, slot(t, &Links::read(t)?)?))
}
