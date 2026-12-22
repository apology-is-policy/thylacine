// libthyla-rs::mycelium -- how processes that were given a connection talk
// (docs/BROWSER-IPC-DESIGN.md, ARCH 18.6).
//
// A channel carries whole messages both ways between its two ends; the kernel calls it a
// hypha. A `Memory` is a block of memory that is an open file, a waterhole there. Both
// cross to the holder of a channel's other end by offer and claim: the offer answers a
// number, a message carries it, and the claim says what is accepted before anything is
// taken. `send_with` and `receive_with` are the three steps in one call each.
//
// What an end's holder must expect from a hostile one is section 8 of the design. In
// short: check what a message says, claim with the largest size you can afford, and
// copy out of a `Memory` whatever you are going to interpret, because the other side may
// still be writing it.

use crate::err::{Error, Result};
use crate::fs::File;
use crate::handle::{Handle, Rights};
use crate::poll::AsFd;
use crate::{
    t_claim, t_dup, t_hypha, t_offer, t_pread, t_pwrite, t_read, t_waterhole, t_write,
    TClaimFile, TOfferFile, T_CLAIM_DROP, T_OFFER_HYPHA, T_OFFER_WATERHOLE,
};
use alloc_crate::vec::Vec;

const NEW_RIGHTS: Rights =
    Rights::from_bits(Rights::READ.bits() | Rights::WRITE.bits() | Rights::TRANSFER.bits());

fn owned(rc: i64, rights: Rights) -> Result<Handle> {
    Error::from_syscall_return(rc).map(|fd| Handle::from_raw(fd as i32, rights))
}

fn narrowed(from: &Handle, rights: Rights) -> Result<Handle> {
    // SAFETY: `from` is open for the length of the call.
    owned(unsafe { t_dup(from.raw() as i64, rights.bits()) }, rights)
}

/// One end of a channel. Whether its calls wait (`t_set_nonblock`) is this handle's own:
/// a copy starts with the same answer, an end that was handed over starts waiting, and
/// no other holder of the end can change it.
pub struct Channel {
    handle: Handle,
}

/// The number of an offer, in front of a message that `send_with` sent.
const OFFER_BYTES: usize = 8;

/// A new channel's two ends. `queue_bytes` is what waits in each direction, 4 to 256 KiB,
/// or 0 for 64 KiB; the largest message is half of it, at most 32 KiB. A child
/// has an end only if `Command` gives it one.
pub fn channel(queue_bytes: u64) -> Result<(Channel, Channel)> {
    // SAFETY: no memory is passed.
    let (a, b) = unsafe { t_hypha(0, queue_bytes) };
    let a = Channel { handle: owned(a, NEW_RIGHTS)? };
    Ok((a, Channel { handle: owned(b, NEW_RIGHTS)? }))
}

impl Channel {
    /// Adopt an end this process was started with.
    ///
    /// # Safety
    /// `fd` must be a handle index that nothing else in this process closes.
    pub unsafe fn from_raw_fd(fd: i32, rights: Rights) -> Channel {
        Channel { handle: Handle::from_raw(fd, rights) }
    }

    /// Another handle to this end, with `rights` out of the ones this has. The end
    /// closes when the last handle to it does.
    pub fn share(&self, rights: Rights) -> Result<Channel> {
        Ok(Channel { handle: narrowed(&self.handle, rights)? })
    }

    /// Send one message, whole or not at all. An empty one cannot be sent
    /// (`InvalidArgument`): it would read as the end.
    pub fn send(&self, message: &[u8]) -> Result<()> {
        if message.is_empty() {
            return Err(Error::InvalidArgument);
        }
        // SAFETY: `message` is readable for its length.
        let rc = unsafe { t_write(self.handle.raw() as i64, message.as_ptr(), message.len()) };
        match Error::from_syscall_return(rc)? {
            n if n as usize == message.len() => Ok(()),
            _ => Err(Error::WriteZero),
        }
    }

    /// Wait for one message, or the part of it that `buf` holds; the next call continues
    /// with the rest. 0: the other end is closed and everything it sent has been read. An
    /// empty `buf` is `InvalidArgument`: its 0 would read as the end.
    pub fn receive(&self, buf: &mut [u8]) -> Result<usize> {
        if buf.is_empty() {
            return Err(Error::InvalidArgument);
        }
        // SAFETY: `buf` is writable for its length.
        let rc = unsafe { t_read(self.handle.raw() as i64, buf.as_mut_ptr(), buf.len()) };
        Error::from_syscall_return(rc).map(|n| n as usize)
    }

    /// Offer open files to whoever holds the other end, each with the most rights they
    /// may have. Answers the number that `claim` takes there. The offer ends unclaimed
    /// when this process closes its last handle to this end, or exits.
    pub fn offer(&self, files: &[(&dyn AsFd, Rights)]) -> Result<u64> {
        let list: Vec<TOfferFile> = files
            .iter()
            .map(|(f, r)| TOfferFile { fd: f.as_raw_fd() as u32, rights: r.bits() })
            .collect();
        // SAFETY: `list` is readable for its entries.
        let rc = unsafe { t_offer(self.handle.raw() as i64, list.as_ptr(), list.len()) };
        Error::from_syscall_return(rc).map(|n| n as u64)
    }

    /// Take the files of offer `number`, all or none, each with exactly the rights asked
    /// for. `InvalidArgument`: one of them is not what `accept` says; `OutOfRange`: there are
    /// more or fewer. After either the offer still waits. `NotFound`: it has ended.
    pub fn claim(&self, number: u64, accept: &[Accept]) -> Result<Vec<Claimed>> {
        let mut list: Vec<TClaimFile> = accept.iter().map(|a| a.0).collect();
        // Before the claim: afterwards a failure would lose the handles.
        let mut got = Vec::new();
        got.try_reserve_exact(list.len()).map_err(|_| Error::NoMemory)?;
        // SAFETY: `list` is readable and writable for its entries.
        let rc = unsafe {
            t_claim(self.handle.raw() as i64, number as i64, list.as_mut_ptr(), list.len(), 0)
        };
        Error::from_syscall_return(rc)?;
        for (f, a) in list.iter().zip(accept) {
            let handle = Handle::from_raw(f.fd, Rights::from_bits(a.0.rights));
            got.push(match f.kinds {
                T_OFFER_HYPHA => Claimed::Channel(Channel { handle }),
                _ => Claimed::Memory(Memory { handle }, f.size),
            });
        }
        Ok(got)
    }

    /// End offer `number` unclaimed: one that waits at this end, or that this process
    /// made on it.
    pub fn drop_offer(&self, number: u64) -> Result<()> {
        // SAFETY: a drop passes no files.
        let rc = unsafe {
            t_claim(self.handle.raw() as i64, number as i64, core::ptr::null_mut(), 0, T_CLAIM_DROP)
        };
        Error::from_syscall_return(rc).map(|_| ())
    }

    /// Offer `files` and send `message` with the number in front, which `receive_with`
    /// expects there, so `message` has to be 8 bytes shorter than the largest. One that
    /// cannot be sent takes its offer back.
    pub fn send_with(&self, message: &[u8], files: &[(&dyn AsFd, Rights)]) -> Result<()> {
        let mut m = Vec::new();
        m.try_reserve_exact(OFFER_BYTES + message.len()).map_err(|_| Error::NoMemory)?;
        let number = self.offer(files)?;
        m.extend_from_slice(&number.to_le_bytes());
        m.extend_from_slice(message);
        self.send(&m).inspect_err(|_| {
            let _ = self.drop_offer(number);
        })
    }

    /// Wait for one message of `send_with`, whole, and claim what came with it. None: the
    /// other end is closed. When the files are not what `accept` says they are dropped,
    /// because nobody else knows their number, and the message is lost with them.
    /// `OutOfRange`: there are more files or fewer, or the message has no number at all.
    pub fn receive_with(&self, accept: &[Accept]) -> Result<Option<(Vec<u8>, Vec<Claimed>)>> {
        // The block size of an end is its largest message.
        let most = crate::fs::metadata::fstat_fd(self.handle.raw())?.blksize() as usize;
        let mut m = Vec::new();
        m.try_reserve_exact(most).map_err(|_| Error::NoMemory)?;
        m.resize(most, 0);
        let n = self.receive(&mut m)?;
        if n == 0 {
            return Ok(None);
        }
        m.truncate(n);
        let number = m.first_chunk::<OFFER_BYTES>().ok_or(Error::OutOfRange)?;
        let number = u64::from_le_bytes(*number);
        let files = self.claim(number, accept).inspect_err(|_| {
            let _ = self.drop_offer(number);
        })?;
        m.drain(..OFFER_BYTES);
        Ok(Some((m, files)))
    }
}

/// What one file of an offer may be, for `Channel::claim`.
#[derive(Clone, Copy)]
pub struct Accept(TClaimFile);

impl Accept {
    /// Memory of at most `size` bytes.
    pub fn memory(rights: Rights, size: u64) -> Accept {
        Accept(TClaimFile { kinds: T_OFFER_WATERHOLE, rights: rights.bits(), size, ..Default::default() })
    }

    /// An end whose queue, the one it reads from, is at most `queue_bytes`.
    pub fn channel(rights: Rights, queue_bytes: u64) -> Accept {
        Accept(TClaimFile { kinds: T_OFFER_HYPHA, rights: rights.bits(), size: queue_bytes, ..Default::default() })
    }
}

/// A claimed file.
pub enum Claimed {
    Channel(Channel),
    /// With its size in bytes.
    Memory(Memory, u64),
}

/// A block of memory that is an open file. Its size never changes once it has one.
pub struct Memory {
    handle: Handle,
}

impl Memory {
    /// `size` bytes, all there and zeroed; at most 128 MiB, and what this process may hold.
    pub fn new(size: u64) -> Result<Memory> {
        // SAFETY: no memory is passed.
        let rc = unsafe { t_waterhole(size, 0) };
        Ok(Memory { handle: owned(rc, NEW_RIGHTS)? })
    }

    /// Adopt a memory this process was started with.
    ///
    /// # Safety
    /// `fd` must be a handle index that nothing else in this process closes.
    pub unsafe fn from_raw_fd(fd: i32, rights: Rights) -> Memory {
        Memory { handle: Handle::from_raw(fd, rights) }
    }

    /// Another handle to the same memory, with `rights` out of the ones this has.
    pub fn share(&self, rights: Rights) -> Result<Memory> {
        Ok(Memory { handle: narrowed(&self.handle, rights)? })
    }

    pub fn size(&self) -> Result<u64> {
        crate::fs::metadata::fstat_fd(self.handle.raw()).map(|m| m.len())
    }

    /// Fill `buf` from `offset`. `UnexpectedEof` when the memory ends first.
    pub fn read_at(&self, mut buf: &mut [u8], mut offset: u64) -> Result<()> {
        while !buf.is_empty() {
            // SAFETY: `buf` is writable for its length.
            let rc = unsafe {
                t_pread(self.handle.raw() as i64, buf.as_mut_ptr(), buf.len(), offset as i64)
            };
            let n = Error::from_syscall_return(rc)? as usize;
            if n == 0 {
                return Err(Error::UnexpectedEof);
            }
            buf = &mut buf[n..];
            offset += n as u64;
        }
        Ok(())
    }

    /// Write all of `buf` at `offset`. An error when the memory ends first.
    pub fn write_at(&self, mut buf: &[u8], mut offset: u64) -> Result<()> {
        while !buf.is_empty() {
            // SAFETY: `buf` is readable for its length.
            let rc = unsafe {
                t_pwrite(self.handle.raw() as i64, buf.as_ptr(), buf.len(), offset as i64)
            };
            let n = Error::from_syscall_return(rc)? as usize;
            if n == 0 {
                return Err(Error::WriteZero);
            }
            buf = &buf[n..];
            offset += n as u64;
        }
        Ok(())
    }

    /// As a plain file, which `Command` takes for a child's standard input.
    pub fn into_file(self) -> File {
        File::from_raw_handle(self.handle)
    }
}

impl AsFd for Channel {
    fn as_raw_fd(&self) -> i32 {
        self.handle.raw()
    }
}

impl AsFd for Memory {
    fn as_raw_fd(&self) -> i32 {
        self.handle.raw()
    }
}
