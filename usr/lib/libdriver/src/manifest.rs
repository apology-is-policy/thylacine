// The driver manifest -- the declarative contract that makes a driver droppable
// and its grant auditable (MENAGERIE.md section 6). The warden's bind database
// is a set of these, one per driver binary; on `DeviceAdded(node)` it matches
// the node's `compatible` against each manifest's `binds`, then intersects the
// node's resources with the matched manifest's `needs` to compute the narrowed
// allowance (resource.rs::resolve).
//
// The on-disk form is the section-6 brace block:
//
//     driver "rp1-eth" {
//         abi      = 1
//         binds    = ["raspberrypi,rp1-eth", "brcm,genet-v5"]
//         needs {
//             mmio = "node:reg"        # the bound node's own reg window(s)
//             irq  = "msi:1"           # one MSI vector (or "node:interrupts")
//             dma  = "pool: 2 MiB"
//         }
//         serves   = "/dev/net/%instance"
//         restart  = on-crash
//         sig      = "<ed25519 over the package>"   # optional; section 9
//     }
//
// `needs` is bounded by the node: the warden intersects the asks with the actual
// node resources, so a manifest can never widen a driver's reach beyond its
// device. That intersection is the I-34 auditable-grant property.
//
// This module is PURE (no libthyla-rs) so the parser is exercised on the host.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::Error;

/// The framework ABI a manifest targets. A driver built on this crate declares
/// `abi = 1`; the warden refuses to bind a manifest whose `abi` it does not
/// implement (forward-compat: a v2 framework can still read a v1 manifest only
/// if it chooses to).
pub const MANIFEST_ABI: u32 = 1;

/// A parsed driver manifest.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Manifest {
    /// The driver's name (the `driver "<name>"` header). Informational +
    /// the supervisor's identity for a bound instance.
    pub name: String,
    /// The framework ABI the driver targets (`MANIFEST_ABI`).
    pub abi: u32,
    /// The `compatible` strings this driver binds, most-specific first by
    /// convention. The warden binds the most-specific match.
    pub binds: Vec<String>,
    /// The declared hardware needs -- the axes the warden grants from the node.
    pub needs: Needs,
    /// The service path the driver publishes; `%instance` expands to the
    /// per-bind instance number (resource.rs::resolve).
    pub serves: String,
    /// The supervisor restart policy on a driver crash.
    pub restart: Restart,
    /// Whether the warden leaves the brought-up driver resident (`Persistent`) or
    /// owns its teardown (`Transient`, the default).
    pub lifecycle: Lifecycle,
    /// Node-match aggregation: `false` (`per-node`, the default) spawns one
    /// driver Proc per matched node; `true` (`gather = all`) collects EVERY
    /// matched node into ONE grant/Proc whose allowance carries all their
    /// resources (TAPESTRY section 18.7 -- the compositor owns both the GPU
    /// and the input functions).
    pub gather: bool,
    /// What becomes of those who mounted the driver's name when it dies: `false`
    /// (`clients = lost`, the default), or `true` (`clients = reopen`): the next
    /// path that crosses such a mount opens the name again, so a new process
    /// serves them (NET-SUPERVISION-DESIGN.md).
    pub reopen: bool,
    /// Fork-grantable capabilities the warden confers on the driver beyond
    /// `CAP_HW_CREATE`, by name (`caps = ["csprng"]`; MENAGERIE.md section 6).
    /// The vocabulary is closed: an unknown name is a parse error, so a typo
    /// can neither widen nor silently narrow a driver. Empty by default. The
    /// warden maps each name to its kernel bit and must hold it itself (I-2).
    pub caps: Vec<Cap>,
    /// An optional package signature -- the section-9 authorization input. Carried
    /// verbatim; this crate neither produces nor verifies it (a warden/policy
    /// concern), it only round-trips the field.
    pub sig: Option<String>,
}

/// A fork-grantable capability a manifest may ask the warden to confer (the
/// `caps = [...]` vocabulary). Named, not numbered: this module is pure (no
/// libthyla-rs), so the warden maps each name to its `T_CAP_*` bit at spawn.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Cap {
    /// `CAP_CSPRNG_READ` (`SYS_GETRANDOM`) -- for a driver that must mint
    /// unguessable tokens: tapestryd's one-shot placement claims (HALCYON.md
    /// 13.7).
    Csprng,
    /// `CAP_POWER` -- to end the machine through `/ctl/power`: power-key
    /// (docs/POWER-DESIGN.md).
    Power,
    /// `CAP_TCB_DIAL` -- to connect to a system service that serves only the
    /// trusted base: power-key stops the file server.
    TcbDial,
}

impl Cap {
    /// The name -> cap half of the vocabulary; `None` for an unknown name
    /// (the parser fails closed on it).
    pub fn parse(name: &str) -> Option<Cap> {
        match name {
            "csprng" => Some(Cap::Csprng),
            "power" => Some(Cap::Power),
            "tcb-dial" => Some(Cap::TcbDial),
            _ => None,
        }
    }

    /// The cap -> name half (`to_text`); the exact inverse of `parse`.
    pub fn name(self) -> &'static str {
        match self {
            Cap::Csprng => "csprng",
            Cap::Power => "power",
            Cap::TcbDial => "tcb-dial",
        }
    }
}

/// The hardware a driver declares it needs. Each axis is a *selection*: the
/// warden supplies the concrete values from the bound node (MMIO/IRQ/PCI) or
/// grants a budget (DMA), never more than the axis names.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Needs {
    pub mmio: MmioNeed,
    pub irq: IrqNeed,
    pub dma: DmaNeed,
    pub pci: PciNeed,
}

impl Needs {
    pub const NONE: Needs = Needs {
        mmio: MmioNeed::None,
        irq: IrqNeed::None,
        dma: DmaNeed::None,
        pci: PciNeed::None,
    };
}

/// What MMIO a driver needs. v1.0 supports the whole-node window set; finer
/// per-window selection is a v1.x refinement (the auditable property -- the
/// grant never exceeds the node -- holds either way).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MmioNeed {
    /// No MMIO.
    None,
    /// `"node:reg"` -- every `reg` window the bound node exposes.
    Node,
}

/// What interrupts a driver needs.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum IrqNeed {
    /// No interrupts.
    None,
    /// `"node:interrupts"` -- the bound node's wired GIC INTID(s).
    Node,
    /// `"msi:N"` -- N MSI vectors. Resolved by the PCIe source (not a DTB node),
    /// so `resolve` against a DTB node yields no INTIDs for this variant; it is
    /// carried for the real-hardware (RPi5 / brcmstb) path.
    Msi(u32),
}

/// What DMA a driver needs -- a budget, not a device resource (DMA is memory the
/// driver allocates, capped by the manifest; the I-34 `dma_max` axis).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DmaNeed {
    /// No DMA.
    None,
    /// `"pool: N"` -- a per-buffer DMA ceiling of N bytes.
    Pool(u64),
}

/// What PCI authority a driver needs. Unlike MMIO/IRQ (sub-resources the warden
/// selects FROM the node), PCI is the node's identity itself: the bound
/// function's `(bus, dev, fn)`, which the driver claims via `SYS_PCI_CLAIM` (the
/// transport BARs are then handle-gated, not allowance-listed -- pci-3). So the
/// grant carries the single bdf the warden read from the bound virtio-PCI node;
/// the I-34 PCI allowance axis (6a). A DTB node supplies no bdf, so `Node`
/// against one grants nothing (fail-closed).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PciNeed {
    /// No PCI claim.
    None,
    /// `"node"` -- the bound node's own `(bus, dev, fn)`.
    Node,
}

/// The supervisor restart policy (MENAGERIE.md section 5 -- supervision).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Restart {
    /// Do not restart on exit.
    Never,
    /// Restart on a crash (a non-zero exit), bounded by the supervisor's
    /// back-off + give-up threshold.
    OnCrash,
    /// Restart on any exit.
    Always,
}

/// Whether the warden leaves a brought-up driver resident or owns its teardown
/// (MENAGERIE.md section 5 -- supervision).
///
/// The same `serve()` blocks either way after signalling READY; the difference is
/// a deployment policy, so it lives in the manifest (the grant DB), not the driver
/// binary. A `transient` bring-up is a proof the warden owns end-to-end; a
/// `persistent` one is a standing service the warden stands up and walks away from.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Lifecycle {
    /// The warden owns the lifecycle. On READY it tears the driver down via
    /// DeviceRemoved (the section-10 revoke + group-terminate -- the audited
    /// surprise-removal path); on a self-exit it reaps. The default: a bring-up
    /// is a proof, not a standing service.
    Transient,
    /// A standing service (e.g. `netd`). On READY the warden leaves it running and
    /// continues the bind ladder, so the driver serves past the bind phase
    /// (reparented to the orphan-adopter when the warden exits). Its hardware
    /// allowance is tied to its own Proc, not the warden's, so the warden's exit
    /// neither revokes the device nor reaps the service.
    Persistent,
}

/// The `serves` of a driver that puts no name into the namespace.
pub const SERVES_NONE: &str = "none";

/// What the warden binds power-key to where it keeps a shutdown without a button. It is no device's name: whoever is
/// started under it has no hardware at all.
pub const SHUTDOWN_KEEPER: &str = "thylacine,shutdown";

impl Manifest {
    /// Whether the driver publishes a name. Only such a driver is given the
    /// right to post one.
    pub fn serves_a_name(&self) -> bool {
        self.serves != SERVES_NONE
    }

    /// Whether the warden starts the driver again when it dies after it was
    /// ready: a standing one whose policy restarts at all. One with a name is
    /// held by others, so it is kept only where its manifest says that they
    /// open it again.
    pub fn is_kept(&self) -> bool {
        self.lifecycle == Lifecycle::Persistent
            && (!self.serves_a_name() || self.reopen)
            && self.restart != Restart::Never
    }

    /// Parse a manifest from its section-6 brace-block text. Returns
    /// `Error::Parse` on any malformed input -- the warden treats a bad manifest
    /// as "this driver is not bindable", never a panic.
    pub fn parse(text: &str) -> Result<Manifest, Error> {
        let toks = tokenize(text)?;
        let mut p = Parser {
            toks: &toks,
            pos: 0,
        };
        let m = p.parse_manifest()?;
        if p.pos != p.toks.len() {
            return Err(Error::Parse); // trailing garbage after the closing brace
        }
        Ok(m)
    }

    /// Emit the canonical section-6 brace-block text. The inverse of `parse`
    /// (`parse(m.to_text())` recovers `m`); used for round-trip testing and as
    /// the documented canonical form. Not used at runtime in v1.0.
    pub fn to_text(&self) -> String {
        let mut s = String::new();
        s.push_str("driver \"");
        s.push_str(&self.name);
        s.push_str("\" {\n");
        push_kv_u32(&mut s, "abi", self.abi);
        s.push_str("    binds = [");
        for (i, b) in self.binds.iter().enumerate() {
            if i != 0 {
                s.push_str(", ");
            }
            s.push('"');
            s.push_str(b);
            s.push('"');
        }
        s.push_str("]\n");
        s.push_str("    needs {\n");
        s.push_str("        mmio = \"");
        s.push_str(mmio_need_str(self.needs.mmio));
        s.push_str("\"\n        irq = \"");
        push_irq_need_str(&mut s, self.needs.irq);
        s.push_str("\"\n        dma = \"");
        push_dma_need_str(&mut s, self.needs.dma);
        s.push_str("\"\n        pci = \"");
        s.push_str(pci_need_str(self.needs.pci));
        s.push_str("\"\n    }\n");
        s.push_str("    serves = \"");
        s.push_str(&self.serves);
        s.push_str("\"\n    restart = ");
        s.push_str(restart_str(self.restart));
        s.push_str("\n    lifecycle = ");
        s.push_str(lifecycle_str(self.lifecycle));
        s.push('\n');
        if self.gather {
            s.push_str("    gather = all\n");
        }
        if self.reopen {
            s.push_str("    clients = reopen\n");
        }
        if !self.caps.is_empty() {
            s.push_str("    caps = [");
            for (i, c) in self.caps.iter().enumerate() {
                if i != 0 {
                    s.push_str(", ");
                }
                s.push('"');
                s.push_str(c.name());
                s.push('"');
            }
            s.push_str("]\n");
        }
        if let Some(sig) = &self.sig {
            s.push_str("    sig = \"");
            s.push_str(sig);
            s.push_str("\"\n");
        }
        s.push_str("}\n");
        s
    }
}

// =============================================================================
// to_text helpers
// =============================================================================

fn push_kv_u32(s: &mut String, key: &str, v: u32) {
    s.push_str("    ");
    s.push_str(key);
    s.push_str(" = ");
    s.push_str(&v.to_string());
    s.push('\n');
}

fn mmio_need_str(n: MmioNeed) -> &'static str {
    match n {
        MmioNeed::None => "none",
        MmioNeed::Node => "node:reg",
    }
}

fn push_irq_need_str(s: &mut String, n: IrqNeed) {
    match n {
        IrqNeed::None => s.push_str("none"),
        IrqNeed::Node => s.push_str("node:interrupts"),
        IrqNeed::Msi(count) => {
            s.push_str("msi:");
            s.push_str(&count.to_string());
        }
    }
}

fn push_dma_need_str(s: &mut String, n: DmaNeed) {
    match n {
        DmaNeed::None => s.push_str("none"),
        DmaNeed::Pool(bytes) => {
            s.push_str("pool:");
            s.push_str(&bytes.to_string());
        }
    }
}

fn pci_need_str(n: PciNeed) -> &'static str {
    match n {
        PciNeed::None => "none",
        PciNeed::Node => "node",
    }
}

fn restart_str(r: Restart) -> &'static str {
    match r {
        Restart::Never => "never",
        Restart::OnCrash => "on-crash",
        Restart::Always => "always",
    }
}

fn lifecycle_str(l: Lifecycle) -> &'static str {
    match l {
        Lifecycle::Transient => "transient",
        Lifecycle::Persistent => "persistent",
    }
}

// =============================================================================
// Tokenizer
// =============================================================================

#[derive(Clone, Debug, PartialEq, Eq)]
enum Tok {
    Ident(String),
    Str(String),
    Int(u64),
    LBrace,
    RBrace,
    LBrack,
    RBrack,
    Eq,
    Comma,
}

fn tokenize(text: &str) -> Result<Vec<Tok>, Error> {
    let bytes = text.as_bytes();
    let mut i = 0usize;
    let mut toks = Vec::new();
    while i < bytes.len() {
        let c = bytes[i];
        match c {
            b' ' | b'\t' | b'\r' | b'\n' => {
                i += 1;
            }
            b'#' => {
                while i < bytes.len() && bytes[i] != b'\n' {
                    i += 1;
                }
            }
            b'{' => {
                toks.push(Tok::LBrace);
                i += 1;
            }
            b'}' => {
                toks.push(Tok::RBrace);
                i += 1;
            }
            b'[' => {
                toks.push(Tok::LBrack);
                i += 1;
            }
            b']' => {
                toks.push(Tok::RBrack);
                i += 1;
            }
            b'=' => {
                toks.push(Tok::Eq);
                i += 1;
            }
            b',' => {
                toks.push(Tok::Comma);
                i += 1;
            }
            b'"' => {
                i += 1; // opening quote
                let start = i;
                while i < bytes.len() && bytes[i] != b'"' {
                    if bytes[i] == b'\n' {
                        return Err(Error::Parse); // unterminated string on this line
                    }
                    i += 1;
                }
                if i >= bytes.len() {
                    return Err(Error::Parse); // unterminated string at EOF
                }
                let s = core::str::from_utf8(&bytes[start..i]).map_err(|_| Error::Parse)?;
                toks.push(Tok::Str(s.to_string()));
                i += 1; // closing quote
            }
            b'0'..=b'9' => {
                let start = i;
                while i < bytes.len() && bytes[i].is_ascii_digit() {
                    i += 1;
                }
                let s = core::str::from_utf8(&bytes[start..i]).map_err(|_| Error::Parse)?;
                let v: u64 = s.parse().map_err(|_| Error::Parse)?;
                toks.push(Tok::Int(v));
            }
            _ if is_ident_byte(c) => {
                let start = i;
                while i < bytes.len() && is_ident_byte(bytes[i]) {
                    i += 1;
                }
                let s = core::str::from_utf8(&bytes[start..i]).map_err(|_| Error::Parse)?;
                toks.push(Tok::Ident(s.to_string()));
            }
            _ => return Err(Error::Parse), // an unexpected byte
        }
    }
    Ok(toks)
}

fn is_ident_byte(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'_' || c == b'-'
}

// =============================================================================
// Recursive-descent parser
// =============================================================================

struct Parser<'a> {
    toks: &'a [Tok],
    pos: usize,
}

impl<'a> Parser<'a> {
    fn peek(&self) -> Option<&Tok> {
        self.toks.get(self.pos)
    }

    fn next(&mut self) -> Result<&Tok, Error> {
        let t = self.toks.get(self.pos).ok_or(Error::Parse)?;
        self.pos += 1;
        Ok(t)
    }

    fn expect(&mut self, want: &Tok) -> Result<(), Error> {
        if self.next()? == want {
            Ok(())
        } else {
            Err(Error::Parse)
        }
    }

    fn expect_ident(&mut self) -> Result<String, Error> {
        match self.next()? {
            Tok::Ident(s) => Ok(s.clone()),
            _ => Err(Error::Parse),
        }
    }

    fn expect_str(&mut self) -> Result<String, Error> {
        match self.next()? {
            Tok::Str(s) => Ok(s.clone()),
            _ => Err(Error::Parse),
        }
    }

    fn parse_manifest(&mut self) -> Result<Manifest, Error> {
        // header: driver "<name>" {
        if self.expect_ident()? != "driver" {
            return Err(Error::Parse);
        }
        let name = self.expect_str()?;
        self.expect(&Tok::LBrace)?;

        let mut abi: Option<u32> = None;
        let mut binds: Option<Vec<String>> = None;
        let mut needs: Option<Needs> = None;
        let mut serves: Option<String> = None;
        let mut restart: Option<Restart> = None;
        let mut lifecycle: Option<Lifecycle> = None;
        let mut gather: Option<bool> = None;
        let mut reopen: Option<bool> = None;
        let mut sig: Option<String> = None;
        let mut caps: Option<Vec<Cap>> = None;

        loop {
            match self.peek() {
                Some(Tok::RBrace) => {
                    self.pos += 1;
                    break;
                }
                Some(Tok::Ident(_)) => {}
                _ => return Err(Error::Parse),
            }
            let key = self.expect_ident()?;
            match key.as_str() {
                "needs" => {
                    if needs.is_some() {
                        return Err(Error::Parse); // duplicate
                    }
                    needs = Some(self.parse_needs()?);
                }
                "abi" => {
                    if abi.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    abi = Some(self.parse_u32()?);
                }
                "binds" => {
                    if binds.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    binds = Some(self.parse_str_list()?);
                }
                "serves" => {
                    if serves.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    serves = Some(self.expect_str()?);
                }
                "restart" => {
                    if restart.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    restart = Some(self.parse_restart()?);
                }
                "lifecycle" => {
                    if lifecycle.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    lifecycle = Some(self.parse_lifecycle()?);
                }
                "gather" => {
                    if gather.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    gather = Some(self.parse_gather()?);
                }
                "clients" => {
                    if reopen.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    reopen = Some(self.parse_clients()?);
                }
                "sig" => {
                    if sig.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    sig = Some(self.expect_str()?);
                }
                "caps" => {
                    if caps.is_some() {
                        return Err(Error::Parse);
                    }
                    self.expect(&Tok::Eq)?;
                    caps = Some(self.parse_caps()?);
                }
                _ => return Err(Error::Parse), // unknown key
            }
        }

        let binds = binds.ok_or(Error::Parse)?;
        if binds.is_empty() {
            return Err(Error::Parse); // a driver that binds nothing is meaningless
        }
        Ok(Manifest {
            name,
            abi: abi.ok_or(Error::Parse)?,
            binds,
            needs: needs.unwrap_or(Needs::NONE),
            serves: serves.ok_or(Error::Parse)?,
            restart: restart.unwrap_or(Restart::OnCrash),
            lifecycle: lifecycle.unwrap_or(Lifecycle::Transient),
            gather: gather.unwrap_or(false),
            reopen: reopen.unwrap_or(false),
            caps: caps.unwrap_or_default(),
            sig,
        })
    }

    /// `caps = ["csprng", ...]`: the closed capability vocabulary. An unknown
    /// or repeated name is a parse error (fail-closed on both).
    fn parse_caps(&mut self) -> Result<Vec<Cap>, Error> {
        let mut out: Vec<Cap> = Vec::new();
        for name in self.parse_str_list()? {
            let cap = Cap::parse(name.as_str()).ok_or(Error::Parse)?;
            if out.contains(&cap) {
                return Err(Error::Parse);
            }
            out.push(cap);
        }
        Ok(out)
    }

    fn parse_needs(&mut self) -> Result<Needs, Error> {
        self.expect(&Tok::LBrace)?;
        let mut mmio: Option<MmioNeed> = None;
        let mut irq: Option<IrqNeed> = None;
        let mut dma: Option<DmaNeed> = None;
        let mut pci: Option<PciNeed> = None;
        loop {
            match self.peek() {
                Some(Tok::RBrace) => {
                    self.pos += 1;
                    break;
                }
                Some(Tok::Ident(_)) => {}
                _ => return Err(Error::Parse),
            }
            let key = self.expect_ident()?;
            self.expect(&Tok::Eq)?;
            let val = self.expect_str()?;
            match key.as_str() {
                "mmio" => {
                    if mmio.is_some() {
                        return Err(Error::Parse);
                    }
                    mmio = Some(parse_mmio_need(&val)?);
                }
                "irq" => {
                    if irq.is_some() {
                        return Err(Error::Parse);
                    }
                    irq = Some(parse_irq_need(&val)?);
                }
                "dma" => {
                    if dma.is_some() {
                        return Err(Error::Parse);
                    }
                    dma = Some(parse_dma_need(&val)?);
                }
                "pci" => {
                    if pci.is_some() {
                        return Err(Error::Parse);
                    }
                    pci = Some(parse_pci_need(&val)?);
                }
                _ => return Err(Error::Parse),
            }
        }
        Ok(Needs {
            mmio: mmio.unwrap_or(MmioNeed::None),
            irq: irq.unwrap_or(IrqNeed::None),
            dma: dma.unwrap_or(DmaNeed::None),
            pci: pci.unwrap_or(PciNeed::None),
        })
    }

    fn parse_u32(&mut self) -> Result<u32, Error> {
        match self.next()? {
            Tok::Int(v) => u32::try_from(*v).map_err(|_| Error::Parse),
            _ => Err(Error::Parse),
        }
    }

    fn parse_str_list(&mut self) -> Result<Vec<String>, Error> {
        self.expect(&Tok::LBrack)?;
        let mut out = Vec::new();
        // empty list
        if self.peek() == Some(&Tok::RBrack) {
            self.pos += 1;
            return Ok(out);
        }
        loop {
            out.push(self.expect_str()?);
            match self.next()? {
                Tok::Comma => {
                    // allow a trailing comma before ]
                    if self.peek() == Some(&Tok::RBrack) {
                        self.pos += 1;
                        break;
                    }
                }
                Tok::RBrack => break,
                _ => return Err(Error::Parse),
            }
        }
        Ok(out)
    }

    fn parse_restart(&mut self) -> Result<Restart, Error> {
        match self.next()? {
            Tok::Ident(s) => match s.as_str() {
                "never" => Ok(Restart::Never),
                "on-crash" => Ok(Restart::OnCrash),
                "always" => Ok(Restart::Always),
                _ => Err(Error::Parse),
            },
            _ => Err(Error::Parse),
        }
    }

    fn parse_lifecycle(&mut self) -> Result<Lifecycle, Error> {
        match self.next()? {
            Tok::Ident(s) => match s.as_str() {
                "transient" => Ok(Lifecycle::Transient),
                "persistent" => Ok(Lifecycle::Persistent),
                _ => Err(Error::Parse),
            },
            _ => Err(Error::Parse),
        }
    }

    fn parse_gather(&mut self) -> Result<bool, Error> {
        match self.next()? {
            Tok::Ident(s) => match s.as_str() {
                "per-node" => Ok(false),
                "all" => Ok(true),
                _ => Err(Error::Parse),
            },
            _ => Err(Error::Parse),
        }
    }

    fn parse_clients(&mut self) -> Result<bool, Error> {
        match self.next()? {
            Tok::Ident(s) => match s.as_str() {
                "lost" => Ok(false),
                "reopen" => Ok(true),
                _ => Err(Error::Parse),
            },
            _ => Err(Error::Parse),
        }
    }
}

// =============================================================================
// `needs` value parsers (the section-6 need strings)
// =============================================================================

fn parse_mmio_need(s: &str) -> Result<MmioNeed, Error> {
    match s.trim() {
        "none" => Ok(MmioNeed::None),
        "node:reg" => Ok(MmioNeed::Node),
        _ => Err(Error::Parse),
    }
}

fn parse_irq_need(s: &str) -> Result<IrqNeed, Error> {
    let s = s.trim();
    if s == "none" {
        return Ok(IrqNeed::None);
    }
    if s == "node:interrupts" {
        return Ok(IrqNeed::Node);
    }
    if let Some(rest) = s.strip_prefix("msi:") {
        let n: u32 = rest.trim().parse().map_err(|_| Error::Parse)?;
        return Ok(IrqNeed::Msi(n));
    }
    Err(Error::Parse)
}

fn parse_dma_need(s: &str) -> Result<DmaNeed, Error> {
    let s = s.trim();
    if s == "none" {
        return Ok(DmaNeed::None);
    }
    if let Some(rest) = s.strip_prefix("pool:") {
        let bytes = parse_size(rest.trim())?;
        if bytes == 0 {
            return Ok(DmaNeed::None);
        }
        return Ok(DmaNeed::Pool(bytes));
    }
    Err(Error::Parse)
}

fn parse_pci_need(s: &str) -> Result<PciNeed, Error> {
    match s.trim() {
        "none" => Ok(PciNeed::None),
        "node" => Ok(PciNeed::Node),
        _ => Err(Error::Parse),
    }
}

/// Parse a byte count with an optional binary unit: `2097152`, `"2 MiB"`,
/// `"2MiB"`, `"512 KiB"`, `"1 GiB"`. Units are binary (1 KiB = 1024). Overflow
/// rejects.
fn parse_size(s: &str) -> Result<u64, Error> {
    let s = s.trim();
    // split the leading digits from the trailing unit
    let digits_end = s.find(|c: char| !c.is_ascii_digit()).unwrap_or(s.len());
    if digits_end == 0 {
        return Err(Error::Parse);
    }
    let num: u64 = s[..digits_end].parse().map_err(|_| Error::Parse)?;
    let unit = s[digits_end..].trim();
    let mult: u64 = match unit.to_ascii_lowercase().as_str() {
        "" | "b" => 1,
        "k" | "kb" | "kib" => 1024,
        "m" | "mb" | "mib" => 1024 * 1024,
        "g" | "gb" | "gib" => 1024 * 1024 * 1024,
        _ => return Err(Error::Parse),
    };
    num.checked_mul(mult).ok_or(Error::Parse)
}

#[cfg(test)]
mod tests {
    use super::*;

    const EXAMPLE: &str = r#"
# the section-6 example
driver "rp1-eth" {
    abi      = 1
    binds    = ["raspberrypi,rp1-eth", "brcm,genet-v5"]
    needs {
        mmio = "node:reg"
        irq  = "msi:1"
        dma  = "pool: 2 MiB"
    }
    serves   = "/dev/net/%instance"
    restart  = on-crash
    sig      = "ed25519-sig-bytes"
}
"#;

    #[test]
    fn parses_the_section6_example() {
        let m = Manifest::parse(EXAMPLE).expect("parse");
        assert_eq!(m.name, "rp1-eth");
        assert_eq!(m.abi, 1);
        assert_eq!(m.binds, ["raspberrypi,rp1-eth", "brcm,genet-v5"]);
        assert_eq!(m.needs.mmio, MmioNeed::Node);
        assert_eq!(m.needs.irq, IrqNeed::Msi(1));
        assert_eq!(m.needs.dma, DmaNeed::Pool(2 * 1024 * 1024));
        assert_eq!(m.serves, "/dev/net/%instance");
        assert_eq!(m.restart, Restart::OnCrash);
        assert_eq!(m.sig.as_deref(), Some("ed25519-sig-bytes"));
    }

    #[test]
    fn round_trips_through_to_text() {
        let m = Manifest::parse(EXAMPLE).expect("parse");
        let text = m.to_text();
        let m2 = Manifest::parse(&text).expect("re-parse");
        assert_eq!(m, m2);
    }

    #[test]
    fn parses_caps_and_round_trips_them() {
        let src = r#"driver "comp" {
            abi = 1
            binds = ["virtio-pci:16"]
            serves = "/dev/comp"
            caps = ["csprng"]
        }"#;
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.caps, [Cap::Csprng]);
        let m2 = Manifest::parse(&m.to_text()).expect("re-parse");
        assert_eq!(m, m2);
    }

    #[test]
    fn every_cap_name_is_its_own_inverse() {
        for (name, cap) in [
            ("csprng", Cap::Csprng),
            ("power", Cap::Power),
            ("tcb-dial", Cap::TcbDial),
        ] {
            assert_eq!(Cap::parse(name), Some(cap));
            assert_eq!(cap.name(), name);
        }
        assert_eq!(Cap::parse("Power"), None);
        assert_eq!(Cap::parse("tcb_dial"), None);
    }

    #[test]
    fn a_standing_driver_without_a_name_is_kept() {
        let m = |serves: &str, lifecycle: &str, restart: &str| {
            Manifest::parse(&alloc::format!(
                r#"driver "x" {{ abi = 1 binds = ["a"] serves = "{serves}" lifecycle = {lifecycle} restart = {restart} }}"#
            ))
            .expect("parse")
        };
        let key = m("none", "persistent", "on-crash");
        assert!(key.is_kept() && !key.serves_a_name());
        assert!(m("none", "persistent", "always").is_kept());
        assert!(!m("none", "persistent", "never").is_kept());
        assert!(!m("none", "transient", "on-crash").is_kept());
        let net = m("/net", "persistent", "on-crash");
        assert!(!net.is_kept() && net.serves_a_name());
    }

    #[test]
    fn a_name_is_kept_where_its_clients_open_it_again() {
        let text = |rest: &str| {
            alloc::format!(
                r#"driver "x" {{ abi = 1 binds = ["a"] serves = "/net" lifecycle = persistent {rest} }}"#
            )
        };
        let m = |rest: &str| Manifest::parse(&text(rest));
        let net = m("clients = reopen").expect("parse");
        assert!(net.is_kept() && net.serves_a_name() && net.reopen);
        assert_eq!(Manifest::parse(&net.to_text()), Ok(net));
        let lost = m("clients = lost").expect("parse");
        assert_eq!(m(""), Ok(lost.clone()));
        assert!(!lost.is_kept() && !lost.reopen);
        assert!(!m("clients = reopen restart = never").expect("parse").is_kept());
        for bad in [
            "clients = again",
            "clients = \"reopen\"",
            "clients reopen",
            "clients = reopen clients = reopen",
        ] {
            assert_eq!(m(bad), Err(Error::Parse), "{bad}");
        }
    }

    #[test]
    fn caps_default_empty() {
        let m = Manifest::parse(EXAMPLE).expect("parse");
        assert!(m.caps.is_empty());
    }

    #[test]
    fn rejects_unknown_repeated_and_duplicate_caps() {
        // The vocabulary is closed (fail-closed on a typo), a name may not
        // repeat within the list, and the key may not repeat in the block.
        let bad = |caps: &str| {
            let src = alloc::format!(
                r#"driver "x" {{ abi = 1 binds = ["a"] serves = "/x" caps = {} }}"#,
                caps
            );
            Manifest::parse(&src).is_err()
        };
        assert!(bad(r#"["frobnicate"]"#));
        assert!(bad(r#"["csprng", "csprng"]"#));
        assert!(bad(r#"["csprng"] caps = ["csprng"]"#));
        // The positive control one variable away: the same block with a
        // well-formed list parses.
        assert!(!bad(r#"["csprng"]"#));
    }

    #[test]
    fn wired_irq_and_no_dma() {
        let src = r#"driver "blk" {
            abi = 1
            binds = ["virtio,mmio"]
            needs { mmio = "node:reg" irq = "node:interrupts" dma = "none" }
            serves = "/dev/blk/%instance"
            restart = always
        }"#;
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.needs.irq, IrqNeed::Node);
        assert_eq!(m.needs.dma, DmaNeed::None);
        assert_eq!(m.restart, Restart::Always);
        assert_eq!(m.sig, None);
    }

    #[test]
    fn defaults_when_optional_fields_absent() {
        // no needs block, no restart, no sig
        let src = r#"driver "x" { abi = 1 binds = ["a"] serves = "/dev/x" }"#;
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.needs, Needs::NONE);
        assert_eq!(m.needs.pci, PciNeed::None); // explicit: the new axis defaults off
        assert_eq!(m.restart, Restart::OnCrash);
        assert_eq!(m.lifecycle, Lifecycle::Transient); // a bring-up is a proof by default
        assert_eq!(m.sig, None);
    }

    #[test]
    fn lifecycle_persistent_parses_and_round_trips() {
        // netd's manifest: a standing service the warden leaves running on READY.
        let src = r#"driver "netd" {
            abi = 1
            binds = ["virtio-pci:1"]
            needs { irq = "node:interrupts" dma = "pool: 64 KiB" pci = "node" }
            serves = "/dev/net/%instance"
            restart = on-crash
            lifecycle = persistent
        }"#;
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.lifecycle, Lifecycle::Persistent);
        // round-trips through the canonical text (emits + re-parses lifecycle)
        let m2 = Manifest::parse(&m.to_text()).expect("re-parse");
        assert_eq!(m, m2);
    }

    #[test]
    fn lifecycle_rejects_bad_value() {
        let src = r#"driver "x" { abi=1 binds=["a"] serves="/x" lifecycle=forever }"#;
        assert!(Manifest::parse(src).is_err());
    }

    #[test]
    fn pci_need_parses_and_round_trips() {
        // a virtio-PCI driver: claims its function (pci = "node"), takes its INTID,
        // a DMA pool, and -- crucially -- NO mmio (the BARs are handle-gated, pci-3).
        let src = r#"driver "netdev-pci" {
            abi = 1
            binds = ["virtio-pci:1"]
            needs { irq = "node:interrupts" dma = "pool: 64 KiB" pci = "node" }
            serves = "/dev/net/%instance"
            restart = on-crash
        }"#;
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.binds, ["virtio-pci:1"]);
        assert_eq!(m.needs.pci, PciNeed::Node);
        assert_eq!(m.needs.mmio, MmioNeed::None); // BARs are not allowance MMIO
        assert_eq!(m.needs.irq, IrqNeed::Node);
        assert_eq!(m.needs.dma, DmaNeed::Pool(64 * 1024));
        // round-trips through the canonical text (emits + re-parses pci = "node")
        let m2 = Manifest::parse(&m.to_text()).expect("re-parse");
        assert_eq!(m, m2);
    }

    #[test]
    fn pci_need_rejects_bad_value() {
        let src = r#"driver "x" { abi=1 binds=["a"] serves="/x" needs { pci="bogus" } }"#;
        assert!(Manifest::parse(src).is_err());
    }

    #[test]
    fn size_units() {
        assert_eq!(parse_size("0").unwrap(), 0);
        assert_eq!(parse_size("4096").unwrap(), 4096);
        assert_eq!(parse_size("2 MiB").unwrap(), 2 * 1024 * 1024);
        assert_eq!(parse_size("2MiB").unwrap(), 2 * 1024 * 1024);
        assert_eq!(parse_size("512 KiB").unwrap(), 512 * 1024);
        assert_eq!(parse_size("1 GiB").unwrap(), 1024 * 1024 * 1024);
        assert_eq!(parse_size("64 B").unwrap(), 64);
        assert!(parse_size("MiB").is_err()); // no number
        assert!(parse_size("4 furlongs").is_err()); // bad unit
        assert!(parse_size("99999999999999999999 GiB").is_err()); // overflow
    }

    #[test]
    fn rejects_malformed() {
        assert!(Manifest::parse("").is_err()); // empty
        assert!(Manifest::parse("driver \"x\" {").is_err()); // unterminated block
        assert!(Manifest::parse("driver x { abi = 1 binds=[\"a\"] serves=\"/x\" }").is_err()); // unquoted name
        assert!(Manifest::parse("driver \"x\" { abi=1 serves=\"/x\" }").is_err()); // missing binds
        assert!(Manifest::parse("driver \"x\" { binds=[\"a\"] serves=\"/x\" }").is_err()); // missing abi
        assert!(Manifest::parse("driver \"x\" { abi=1 binds=[\"a\"] }").is_err()); // missing serves
        assert!(Manifest::parse("driver \"x\" { abi=1 binds=[] serves=\"/x\" }").is_err()); // empty binds
        assert!(
            Manifest::parse("driver \"x\" { abi=1 abi=2 binds=[\"a\"] serves=\"/x\" }").is_err()
        ); // duplicate key
        assert!(
            Manifest::parse("driver \"x\" { abi=1 binds=[\"a\"] serves=\"/x\" bogus=1 }").is_err()
        ); // unknown key
        assert!(Manifest::parse(
            "driver \"x\" { abi=1 binds=[\"a\"] serves=\"/x\" needs { mmio=\"node:bogus\" } }"
        )
        .is_err()); // bad need value
        assert!(Manifest::parse(
            "driver \"x\" { abi=1 binds=[\"a\"] serves=\"/x\" restart=sometimes }"
        )
        .is_err()); // bad restart
        assert!(
            Manifest::parse("driver \"x\" { abi=1 binds=[\"a\"] serves=\"/x\" } extra").is_err()
        );
        // trailing garbage
    }

    #[test]
    fn comments_and_whitespace_tolerant() {
        let src = "  # lead\n driver \"x\"{abi=1 # inline\n binds=[\"a\"]serves=\"/x\"}  # trail\n";
        let m = Manifest::parse(src).expect("parse");
        assert_eq!(m.name, "x");
        assert_eq!(m.binds, ["a"]);
    }
}
