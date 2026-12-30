//! Blocking qualification client, deliberately separate from future UI clients.
//! Uses a fresh native /srv connection from this real foreground process.
use ::alloc::{vec, vec::Vec};
use libhalcyon::{
    interaction_body::{Request, Response, Scope},
    interaction_wire::{Header, Mode, Operation, MAX_RECORD},
};
use libthyla_rs::{fs::File, handle::Rights, *};
pub(crate) type Result<T> = core::result::Result<T, &'static str>;
pub(crate) struct Client {
    _root: File,
    file: File,
    next: u64,
    pub(crate) last_errno: i64,
    pub(crate) scope: Scope,
}
fn file(fd: i64) -> Result<File> {
    if fd < 0 {
        t_putstr(&::alloc::format!("clipboard-probe: open errno {}\n", fd));
        return Err("open");
    }
    Ok(unsafe { File::from_raw_fd(fd as i32, Rights::READ | Rights::WRITE) })
}
impl Client {
    fn connect() -> Result<Self> {
        let (mut c, session) = Self::open(false)?;
        // Foreground handoff and its observer notification are ordered on a
        // separate channel. A stale pre-authority nomination may be Gone. Only
        // registration retries; each attempt has a new ID and a strict bound.
        // Never apply this policy to CommitCopy (its outcome may be unknown).
        for attempt in 0..8 {
            match c.register(session) {
                Ok(()) => return Ok(c),
                Err(_) if attempt < 7 && matches!(c.last_errno, -2 | -16) => {
                    time::sleep(time::Duration::from_millis(20))
                        .map_err(|_| "registration wait")?;
                }
                Err(e) => return Err(e),
            }
        }
        Err("registration deadline")
    }
    /// A connection that has said Hello, and the session: by the terminal's locator, or
    /// by `own`, for a process with a tile. The service takes one new connection of a
    /// process at a time, and one that was just dropped can still be the one.
    pub(crate) fn open(own: bool) -> Result<(Self, u64)> {
        for _ in 0..20 {
            if let Ok(found) = Self::open_once(own) {
                return Ok(found);
            }
            time::sleep(time::Duration::from_millis(50)).map_err(|_| "connection wait")?;
        }
        Self::open_once(own)
    }
    fn open_once(own: bool) -> Result<(Self, u64)> {
        let mut addr = env::var("HALCYON_INTERACTION").ok_or("no interaction locator")?;
        if own {
            let at = interaction_native::parse_locator(addr.as_bytes()).ok_or("locator shape")?;
            let service = core::str::from_utf8(at.own().service).map_err(|_| "locator text")?;
            let token = core::str::from_utf8(at.own().token).map_err(|_| "locator text")?;
            addr = ::alloc::format!("/srv/{service}/{token}/interaction");
        }
        if !addr.starts_with("/srv/") {
            return Err("bad locator");
        }
        let split = addr[5..].find('/').ok_or("locator shape")? + 5;
        let root = file(unsafe { t_open(T_WALK_OPEN_FROM_ROOT, addr.as_ptr(), split, T_OREAD) })?;
        let path = &addr[split + 1..];
        let child =
            file(unsafe { t_open(root.as_raw_fd() as i64, path.as_ptr(), path.len(), T_ORDWR) })?;
        let mut c = Self {
            _root: root,
            file: child,
            next: 1,
            last_errno: 0,
            scope: Scope {
                session: 1,
                controller: 1,
                context: 1,
                epoch: 1,
            },
        };
        let b = c.call(Request::Hello)?;
        let Response::Hello { session } =
            Response::decode(&b, Operation::Hello, 1).map_err(|_| "hello reply")?
        else {
            return Err("hello body");
        };
        Ok((c, session))
    }
    /// Once; a refusal's errno is in `last_errno`.
    pub(crate) fn register(&mut self, session: u64) -> Result<()> {
        let id = self.next;
        let b = self.call(Request::Bind {
            session,
            context: 1,
            epoch: 1,
        })?;
        let Response::Bound { controller } =
            Response::decode(&b, Operation::BindController, id).map_err(|_| "bind reply")?
        else {
            return Err("bind body");
        };
        self.scope = Scope {
            session,
            controller,
            context: 1,
            epoch: 1,
        };
        Ok(())
    }
    pub(crate) fn call(&mut self, q: Request<'_>) -> Result<Vec<u8>> {
        let id = self.next;
        self.next += 1;
        self.last_errno = 0;
        let bytes = q.encode(id).map_err(|_| "encode")?;
        // Split the HIN1 envelope/body independently of 9P frame boundaries.
        for (i, part) in bytes.chunks(2573).enumerate() {
            let n = unsafe {
                t_pwrite(
                    self.file.as_raw_fd() as i64,
                    part.as_ptr(),
                    part.len(),
                    (i * 2573) as i64,
                )
            };
            if n != part.len() as i64 {
                self.last_errno = n;
                t_putstr(&::alloc::format!(
                    "clipboard-probe: request {} write result {}\n",
                    id,
                    n
                ));
                return Err("request write");
            }
        }
        let mut bytes = vec![0; 24];
        let mut got = 0;
        while got < bytes.len() {
            let n = unsafe {
                t_pread(
                    self.file.as_raw_fd() as i64,
                    bytes[got..].as_mut_ptr(),
                    bytes.len() - got,
                    got as i64,
                )
            };
            if n <= 0 {
                return Err("reply header");
            }
            got += n as usize;
        }
        let h = Header::decode(&bytes).map_err(|_| "reply envelope")?;
        if h.request_id != id || !h.response || h.length > MAX_RECORD {
            return Err("reply identity");
        }
        bytes.resize(h.length, 0);
        while got < bytes.len() {
            let count = (bytes.len() - got).min(3001);
            let n = unsafe {
                t_pread(
                    self.file.as_raw_fd() as i64,
                    bytes[got..].as_mut_ptr(),
                    count,
                    got as i64,
                )
            };
            if n <= 0 || n as usize > count {
                return Err("reply fragment");
            }
            got += n as usize;
        }
        Ok(bytes)
    }
    fn get(&mut self) -> Result<(u64, u64, usize)> {
        let id = self.next;
        let b = self.call(Request::Get { scope: self.scope })?;
        match Response::decode(&b, Operation::GetClipboard, id).map_err(|_| "get reply")? {
            Response::Clipboard {
                transfer,
                generation,
                length,
            } => Ok((transfer, generation, length as usize)),
            _ => Err("get body"),
        }
    }
    fn read(&mut self, transfer: u64, offset: usize, count: u32) -> Result<Vec<u8>> {
        let id = self.next;
        let b = self.call(Request::Read {
            transfer,
            offset: offset as u32,
            count,
        })?;
        match Response::decode(&b, Operation::ReadClipboard, id).map_err(|_| "read reply")? {
            Response::Read { offset: got, data } if got == offset as u32 => Ok(data.to_vec()),
            _ => Err("read body"),
        }
    }
}
fn payload() -> Vec<u8> {
    (0..20000).map(|i| b'a' + (i % 26) as u8).collect()
}
/// The clipboard's value as this path reads it, in a connection of its own.
pub(crate) fn current() -> Result<Vec<u8>> {
    let mut c = Client::connect()?;
    c.call(Request::Mode {
        scope: c.scope,
        sequence: 1,
        mode: Mode::Normal,
        readonly: false,
        label: "clipboard qualification",
    })?;
    let (transfer, _, length) = c.get()?;
    let mut bytes = Vec::new();
    while bytes.len() < length {
        let part = c.read(transfer, bytes.len(), 9000)?;
        if part.is_empty() {
            return Err("early snapshot EOF");
        }
        bytes.extend_from_slice(&part);
    }
    c.call(Request::Cancel { transfer })?;
    c.call(Request::Unbind { scope: c.scope })?;
    Ok(bytes)
}
/// Replace the clipboard with `text`, in a connection of its own.
pub(crate) fn publish(text: &[u8]) -> Result<()> {
    let mut c = Client::connect()?;
    c.replace(text)?;
    c.call(Request::Unbind { scope: c.scope })?;
    Ok(())
}
impl Client {
    pub(crate) fn replace(&mut self, text: &[u8]) -> Result<()> {
        let (transfer, generation) = self.staged(text)?;
        self.commit(transfer, generation)
    }
    /// All of a copy but its commit.
    pub(crate) fn staged(&mut self, text: &[u8]) -> Result<(u64, u64)> {
        let c = self;
        let (old, generation, _) = c.get()?;
        c.call(Request::Cancel { transfer: old })?;
        let id = c.next;
        let b = c.call(Request::Begin {
            scope: c.scope,
            length: text.len() as u32,
        })?;
        let Response::Begun { transfer } =
            Response::decode(&b, Operation::BeginCopy, id).map_err(|_| "begin reply")?
        else {
            return Err("begin body");
        };
        for (i, part) in text.chunks(16384).enumerate() {
            c.call(Request::Write {
                transfer,
                offset: (i * 16384) as u32,
                data: part,
            })?;
        }
        Ok((transfer, generation))
    }
    pub(crate) fn commit(&mut self, transfer: u64, generation: u64) -> Result<()> {
        let c = self;
        let id = c.next;
        let b = c.call(Request::Commit {
            scope: c.scope,
            transfer,
            expected: generation,
        })?;
        if Response::decode(&b, Operation::CommitCopy, id).map_err(|_| "commit reply")?
            != (Response::Committed {
                generation: generation + 1,
            })
        {
            return Err("commit generation");
        }
        Ok(())
    }
    /// The clipboard's text, or the errno its admission was refused with.
    pub(crate) fn text(&mut self) -> Result<core::result::Result<Vec<u8>, i64>> {
        let (transfer, length) = match self.get() {
            Ok((transfer, _, length)) => (transfer, length),
            Err(_) => return Ok(Err(self.last_errno)),
        };
        let mut bytes = Vec::new();
        while bytes.len() < length {
            let part = self.read(transfer, bytes.len(), 9000)?;
            if part.is_empty() {
                return Err("early snapshot EOF");
            }
            bytes.extend_from_slice(&part);
        }
        self.call(Request::Cancel { transfer })?;
        Ok(Ok(bytes))
    }
}

/// Bind, then ask for the clipboard. The outer result is the bind's. The inner one is
/// the read, its errno kept so that a refusal can be told from a failure.
pub(crate) fn read_errno() -> Result<core::result::Result<Vec<u8>, i64>> {
    let mut c = Client::connect()?;
    let found = c.text()?;
    if found.is_ok() {
        c.call(Request::Unbind { scope: c.scope })?;
    }
    Ok(found)
}

/// The bar shows what this program says of itself, and no longer than it is registered:
/// it still runs when it has given that up.
fn modes(c: &mut Client) -> Result<()> {
    let pause = time::Duration::from_millis(700);
    let said = [
        (Mode::Insert, false),
        (Mode::Visual, false),
        (Mode::Command, false),
        (Mode::Normal, true),
    ];
    for (sequence, (mode, readonly)) in (2..).zip(said) {
        time::sleep(pause).map_err(|_| "pause")?;
        c.call(Request::Mode {
            scope: c.scope,
            sequence,
            mode,
            readonly,
            label: "clipboard qualification",
        })?;
    }
    time::sleep(pause).map_err(|_| "pause")?;
    c.call(Request::Unbind { scope: c.scope })?;
    time::sleep(pause).map_err(|_| "pause")?;
    // Its end would take the mode from the bar too: by here it has gone.
    t_putstr("clipboard-probe: modes GIVEN UP\n");
    Ok(())
}

fn test(mode: &str) -> Result<()> {
    if !matches!(mode, "copy" | "read" | "hold" | "park" | "modes") {
        return Err("mode");
    }
    let mut c = Client::connect()?;
    c.call(Request::Mode {
        scope: c.scope,
        sequence: 1,
        mode: Mode::Normal,
        readonly: false,
        label: "clipboard qualification",
    })?;
    if mode == "modes" {
        return modes(&mut c);
    }
    if mode == "park" {
        // A real foreground owner in each terminal retains its own native
        // connection, without using one of the two read-snapshot slots.
        t_putstr("clipboard-probe: controller PARKED\n");
        let mut key = [0u8; 1];
        if unsafe { t_read(0, key.as_mut_ptr(), 1) } <= 0 {
            return Err("park input");
        }
        let mut output = [0u8; 24];
        if unsafe {
            t_pread(
                c.file.as_raw_fd() as i64,
                output.as_mut_ptr(),
                output.len(),
                0,
            )
        } >= 0
        {
            return Err("park connection survived SAK");
        }
        drop(c);
        let mut c = Client::connect()?;
        let (transfer, _, _) = c.get()?;
        c.call(Request::Cancel { transfer })?;
        c.call(Request::Unbind { scope: c.scope })?;
        return Ok(());
    }
    let expected = payload();
    if mode == "copy" {
        let (old, generation, _) = c.get()?;
        c.call(Request::Cancel { transfer: old })?;
        let id = c.next;
        let b = c.call(Request::Begin {
            scope: c.scope,
            length: expected.len() as u32,
        })?;
        let Response::Begun { transfer } =
            Response::decode(&b, Operation::BeginCopy, id).map_err(|_| "begin reply")?
        else {
            return Err("begin body");
        };
        for (i, part) in expected.chunks(16384).enumerate() {
            c.call(Request::Write {
                transfer,
                offset: (i * 16384) as u32,
                data: part,
            })?;
        }
        let id = c.next;
        let b = c.call(Request::Commit {
            scope: c.scope,
            transfer,
            expected: generation,
        })?;
        if Response::decode(&b, Operation::CommitCopy, id).map_err(|_| "commit reply")?
            != (Response::Committed {
                generation: generation + 1,
            })
        {
            return Err("commit generation");
        }
    }
    let (transfer, _, length) = c.get()?;
    if length != expected.len() {
        return Err("snapshot length");
    }
    let mut bytes = Vec::new();
    while bytes.len() < length {
        let part = c.read(transfer, bytes.len(), 9000)?;
        if part.is_empty() {
            return Err("early snapshot EOF");
        }
        bytes.extend_from_slice(&part);
    }
    if bytes != expected {
        return Err("snapshot bytes");
    }
    if mode == "hold" {
        t_putstr("clipboard-probe: SAK READY\n");
        let mut key = [0u8; 1];
        if unsafe { t_read(0, key.as_mut_ptr(), 1) } <= 0 {
            return Err("hold input");
        }
        let mut output = [0u8; 64];
        if unsafe {
            t_pread(
                c.file.as_raw_fd() as i64,
                output.as_mut_ptr(),
                output.len(),
                0,
            )
        } >= 0
        {
            return Err("SAK retained old connection");
        }
        drop(c);
        let mut c = Client::connect()?;
        let (transfer, _, length) = c.get()?;
        if length != expected.len() || c.read(transfer, 0, 100)? != expected[..100] {
            return Err("post-SAK reconnect");
        }
        c.call(Request::Cancel { transfer })?;
        c.call(Request::Unbind { scope: c.scope })?;
    } else {
        c.call(Request::Cancel { transfer })?;
        c.call(Request::Unbind { scope: c.scope })?;
    }
    Ok(())
}
pub fn run() -> i64 {
    let arg = env::args().nth(2).unwrap_or(b"copy");
    let mode = core::str::from_utf8(arg).unwrap_or("invalid");
    let result = if mode.starts_with("async") {
        crate::clipboard_async::test(mode)
    } else if mode.starts_with("own") {
        crate::own_tile::test(mode)
    } else if mode.starts_with("jobs") {
        crate::jobs::test(mode)
    } else {
        test(mode)
    };
    match result {
        Ok(()) => {
            t_putstr(&::alloc::format!("clipboard-probe: {} PASS\n", mode));
            0
        }
        Err(e) => {
            t_putstr(&::alloc::format!(
                "clipboard-probe: FAIL {} -- {}\n",
                mode,
                e
            ));
            1
        }
    }
}
