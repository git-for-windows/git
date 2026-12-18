use sirocco::deflate::{compress_bound, Encoder, Flush, Level, TABLES_LEN};
use sirocco::inflate::{Decoder, Error};
use sirocco::Format;
use std::cell::RefCell;
use std::ffi::c_void;
use std::mem::MaybeUninit;
use std::os::raw::{c_char, c_int};
use std::slice;

// zlib's return codes and flush values, as defined in zlib.h.
const Z_OK: c_int = 0;
const Z_STREAM_END: c_int = 1;
const Z_NEED_DICT: c_int = 2;
const Z_STREAM_ERROR: c_int = -2;
const Z_DATA_ERROR: c_int = -3;
const Z_BUF_ERROR: c_int = -5;
const Z_NO_FLUSH: c_int = 0;
const Z_PARTIAL_FLUSH: c_int = 1;
const Z_SYNC_FLUSH: c_int = 2;
const Z_FULL_FLUSH: c_int = 3;
const Z_FINISH: c_int = 4;

/// The buffer size sirocco streams through fastest.
const BUF_LEN: usize = 256 << 10;

unsafe fn input<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
    if len == 0 {
        &[]
    } else {
        slice::from_raw_parts(ptr, len)
    }
}

unsafe fn output<'a>(ptr: *mut u8, len: usize) -> &'a mut [MaybeUninit<u8>] {
    if len == 0 {
        &mut []
    } else {
        slice::from_raw_parts_mut(ptr.cast(), len)
    }
}

fn copy_output(out: &mut [MaybeUninit<u8>], bytes: &[u8]) {
    let dest = out[..bytes.len()].as_mut_ptr().cast();
    // The Rust buffer and the caller's output are disjoint, and the
    // destination need not be initialized.
    unsafe { bytes.as_ptr().copy_to_nonoverlapping(dest, bytes.len()) };
}

/// An inflate stream.
///
/// sirocco decodes into a buffer that must start with the stream's earlier
/// output, whereas zlib's callers may pass unrelated buffers in each call.
/// Decode into `buf` to retain the history across calls, but limit each
/// decode to the space the caller has left.
///
/// Git inflates hundreds of thousands of small objects, so released streams
/// are kept for reuse (see `SPARE_INFLATE`) rather than set up from scratch.
pub struct Inflate {
    decoder: Decoder,
    buf: Vec<u8>,
    pos: usize,
    done: bool,
}

thread_local! {
    /// A released zlib and gzip inflate stream, for reuse.
    static SPARE_INFLATE: RefCell<[Option<Box<Inflate>>; 2]> = RefCell::new([None, None]);
}

impl Inflate {
    fn run(
        &mut self,
        input: &[u8],
        out: &mut [MaybeUninit<u8>],
        consumed: &mut usize,
        produced: &mut usize,
    ) -> Result<(), Error> {
        if self.done {
            return Ok(());
        }
        loop {
            if self.pos == self.buf.len() && *produced < out.len() {
                self.pos -= self.decoder.make_room(&mut self.buf);
            }
            let end = self.pos + (out.len() - *produced).min(self.buf.len() - self.pos);
            let p = match self
                .decoder
                .decompress(&input[*consumed..], &mut self.buf[..end], false)
            {
                Ok(p) => p,
                Err(Error::BufferFull) => return Ok(()),
                Err(e) => return Err(e),
            };
            copy_output(&mut out[*produced..], p.output);
            *consumed += p.consumed;
            *produced += p.output.len();
            self.pos += p.output.len();
            self.done = p.done;
            if p.done || !p.full || *produced == out.len() {
                return Ok(());
            }
        }
    }
}

fn error_message(e: Error) -> &'static [u8] {
    match e {
        Error::ChecksumMismatch => b"checksum mismatch in compressed data\0",
        Error::PresetDictionary => b"zlib stream needs a preset dictionary\0",
        _ => b"invalid compressed data\0",
    }
}

/// Start inflating a zlib stream, or a gzip stream if `gzip` is non-zero.
#[no_mangle]
pub extern "C" fn git_sirocco_inflate_new(gzip: c_int) -> *mut c_void {
    let slot = (gzip != 0) as usize;
    let spare = SPARE_INFLATE
        .try_with(|spare| spare.borrow_mut()[slot].take())
        .ok()
        .flatten();
    let s = match spare {
        Some(mut s) => {
            s.decoder.reset();
            s.pos = 0;
            s.done = false;
            s
        }
        None => Box::new(Inflate {
            decoder: Decoder::new(if gzip != 0 {
                Format::Gzip
            } else {
                Format::Zlib
            }),
            buf: vec![0; BUF_LEN],
            pos: 0,
            done: false,
        }),
    };
    Box::into_raw(s).cast()
}

/// Inflate like zlib's `inflate()`, returning its status codes.
///
/// # Safety
/// `strm` must come from `git_sirocco_inflate_new()`, `next_in` must point
/// to `avail_in` readable bytes and `next_out` to `avail_out` writable bytes
/// (either may be NULL if its length is zero). `consumed`, `produced` and
/// `msg` must be writable.
#[no_mangle]
pub unsafe extern "C" fn git_sirocco_inflate(
    strm: *mut c_void,
    next_in: *const u8,
    avail_in: usize,
    next_out: *mut u8,
    avail_out: usize,
    flush: c_int,
    consumed: *mut usize,
    produced: *mut usize,
    msg: *mut *const c_char,
) -> c_int {
    let s = &mut *strm.cast::<Inflate>();
    *consumed = 0;
    *produced = 0;
    match s.run(
        input(next_in, avail_in),
        output(next_out, avail_out),
        &mut *consumed,
        &mut *produced,
    ) {
        Err(e) => {
            *msg = error_message(e).as_ptr().cast();
            if e == Error::PresetDictionary {
                Z_NEED_DICT
            } else {
                Z_DATA_ERROR
            }
        }
        Ok(()) if s.done => Z_STREAM_END,
        // As zlib, report no progress, or an unfinished Z_FINISH, as a
        // buffer error.
        Ok(()) if (*consumed == 0 && *produced == 0) || flush == Z_FINISH => Z_BUF_ERROR,
        Ok(()) => Z_OK,
    }
}

/// Release an inflate stream.
///
/// # Safety
/// `strm` must come from `git_sirocco_inflate_new()` and not be used again.
#[no_mangle]
pub unsafe extern "C" fn git_sirocco_inflate_free(strm: *mut c_void) {
    let s = Box::from_raw(strm.cast::<Inflate>());
    let slot = (s.decoder.format() == Format::Gzip) as usize;
    let _ = SPARE_INFLATE.try_with(|spare| {
        spare.borrow_mut()[slot].get_or_insert(s);
    });
}

/// A deflate stream.
///
/// sirocco compresses from a buffer that must start with the stream's
/// earlier input, whereas zlib's callers may pass unrelated buffers in each
/// call. A stream that can finish in its first call is compressed straight
/// from the caller's input; otherwise its input is copied into `buf`.
///
/// As with `Inflate`, released tables and buffers are kept for reuse (see
/// `SPARE_DEFLATE`).
pub struct Deflate {
    encoder: Encoder,
    buf: Vec<u8>,
    output: Vec<u8>,
    started: bool,
    finishing: bool,
    done: bool,
}

type DeflateBuffers = (Box<[u16]>, Vec<u8>, Vec<u8>);

thread_local! {
    /// A released deflate stream's tables and buffer, for reuse.
    static SPARE_DEFLATE: RefCell<Option<DeflateBuffers>> = RefCell::new(None);
}

impl Deflate {
    fn run(
        &mut self,
        input: &[u8],
        out: &mut [MaybeUninit<u8>],
        flush: Flush,
        consumed: &mut usize,
        produced: &mut usize,
    ) {
        if self.done || out.is_empty() {
            return;
        }
        let out_cap = out.len().min(BUF_LEN);
        if self.output.len() < out_cap {
            self.output.resize(out_cap, 0);
        }
        if !self.started
            && flush == Flush::Finish
            && compress_bound(self.encoder.format(), input.len()) <= out_cap
        {
            self.started = true;
            self.finishing = true;
            let p = self
                .encoder
                .compress(input, &mut self.output[..out_cap], flush);
            assert!(p.done, "the output buffer was smaller than compress_bound");
            copy_output(out, p.output);
            *consumed = p.consumed;
            *produced = p.output.len();
            self.done = true;
            return;
        }
        self.started = true;
        if self.buf.capacity() < BUF_LEN {
            self.buf.reserve_exact(BUF_LEN - self.buf.len());
        }
        loop {
            if *consumed < input.len() && self.buf.len() == BUF_LEN {
                let dropped = self.encoder.make_room(&mut self.buf);
                self.buf.truncate(BUF_LEN - dropped);
            }
            let n = (input.len() - *consumed).min(BUF_LEN - self.buf.len());
            self.buf.extend_from_slice(&input[*consumed..*consumed + n]);
            *consumed += n;
            let all_in = *consumed == input.len();
            let flush = if all_in { flush } else { Flush::None };
            if flush == Flush::Finish {
                self.finishing = true;
            }
            let cap = (out.len() - *produced).min(out_cap);
            let p = self
                .encoder
                .compress(&self.buf, &mut self.output[..cap], flush);
            copy_output(&mut out[*produced..], p.output);
            let (used, len, done, full) = (p.consumed, p.output.len(), p.done, p.full);
            *produced += len;
            if done {
                self.done = true;
                return;
            }
            if *produced == out.len() || (all_in && !full) || (n == 0 && used == 0 && len == 0) {
                return;
            }
        }
    }
}

/// Start deflating a zlib stream, or a raw DEFLATE stream if `raw` is
/// non-zero, at zlib's compression `level`. Returns NULL for an invalid
/// level.
#[no_mangle]
pub extern "C" fn git_sirocco_deflate_new(level: c_int, raw: c_int) -> *mut c_void {
    let level = match level {
        -1 => Level::DEFAULT,
        0..=9 => Level::new(level as u8),
        _ => return std::ptr::null_mut(),
    };
    let format = if raw != 0 {
        Format::Deflate
    } else {
        Format::Zlib
    };
    let (tables, mut buf, output) = SPARE_DEFLATE
        .try_with(|slot| slot.borrow_mut().take())
        .ok()
        .flatten()
        .unwrap_or_else(|| {
            (
                vec![0; TABLES_LEN].into_boxed_slice(),
                Vec::new(),
                Vec::new(),
            )
        });
    buf.clear();
    Box::into_raw(Box::new(Deflate {
        encoder: Encoder::with_tables(format, level, tables),
        buf,
        output,
        started: false,
        finishing: false,
        done: false,
    }))
    .cast()
}

/// Deflate like zlib's `deflate()`, returning its status codes.
///
/// # Safety
/// `strm` must come from `git_sirocco_deflate_new()`, `next_in` must point
/// to `avail_in` readable bytes and `next_out` to `avail_out` writable bytes
/// (either may be NULL if its length is zero). `consumed` and `produced`
/// must be writable.
#[no_mangle]
pub unsafe extern "C" fn git_sirocco_deflate(
    strm: *mut c_void,
    next_in: *const u8,
    avail_in: usize,
    next_out: *mut u8,
    avail_out: usize,
    flush: c_int,
    consumed: *mut usize,
    produced: *mut usize,
) -> c_int {
    *consumed = 0;
    *produced = 0;
    let s = &mut *strm.cast::<Deflate>();
    let flush = match flush {
        Z_NO_FLUSH => Flush::None,
        Z_PARTIAL_FLUSH => Flush::Partial,
        Z_SYNC_FLUSH => Flush::Sync,
        Z_FULL_FLUSH => Flush::Full,
        Z_FINISH => Flush::Finish,
        _ => return Z_STREAM_ERROR,
    };
    s.run(
        input(next_in, avail_in),
        output(next_out, avail_out),
        flush,
        &mut *consumed,
        &mut *produced,
    );
    if s.done {
        Z_STREAM_END
    } else if *consumed == 0 && *produced == 0 {
        Z_BUF_ERROR
    } else {
        Z_OK
    }
}

/// The most bytes a stream of `len` input bytes compresses to when it is
/// compressed with `Z_FINISH` and no other flushes.
///
/// # Safety
/// `strm` must come from `git_sirocco_deflate_new()`.
#[no_mangle]
pub unsafe extern "C" fn git_sirocco_deflate_bound(strm: *const c_void, len: usize) -> usize {
    compress_bound((*strm.cast::<Deflate>()).encoder.format(), len)
}

/// Release a deflate stream. As zlib's `deflateEnd()`, returns
/// `Z_DATA_ERROR` if the stream was started but not finished.
///
/// # Safety
/// `strm` must come from `git_sirocco_deflate_new()` and not be used again.
#[no_mangle]
pub unsafe extern "C" fn git_sirocco_deflate_end(strm: *mut c_void) -> c_int {
    let s = *Box::from_raw(strm.cast::<Deflate>());
    let status = if s.started && !s.finishing {
        Z_DATA_ERROR
    } else {
        Z_OK
    };
    let spare = (s.encoder.into_tables(), s.buf, s.output);
    let _ = SPARE_DEFLATE.try_with(|slot| {
        slot.borrow_mut().get_or_insert(spare);
    });
    status
}
