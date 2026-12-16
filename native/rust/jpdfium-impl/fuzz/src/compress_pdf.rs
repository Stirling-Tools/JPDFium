#![no_main]

use libfuzzer_sys::fuzz_target;
use std::io::Cursor;

// The production pipeline decompresses every FlateDecode stream before
// recompressing it, and that decompression applies no decoded-size limit.
// A small, highly compressed input could therefore expand without bound
// and starve the campaign. Pre-scan with lopdf's bounded decoder and skip
// inputs whose decoded streams exceed the budget; the scan itself is
// bounded because the limited decoder rejects an over-cap stream without
// allocating all of it.
const MAX_DECODED_PER_STREAM: usize = 16 * 1024 * 1024;
const MAX_DECODED_TOTAL: usize = 64 * 1024 * 1024;

fn decoded_within_budget(data: &[u8]) -> bool {
    let Ok(doc) = lopdf::Document::load_from(Cursor::new(data)) else {
        return true; // unparseable here fails fast in the compress impl too
    };
    let mut total = 0usize;
    for object in doc.objects.values() {
        let lopdf::Object::Stream(stream) = object else {
            continue;
        };
        // Only FlateDecode streams expand through the decompress path.
        // Other filters (DCTDecode and friends) are left untouched by it,
        // and unfiltered streams are already decoded, bounded by the
        // input size checked in the fuzz target.
        let is_flate = matches!(stream.filters(), Ok(filters)
            if filters.iter().any(|f| *f == b"FlateDecode"));
        if !is_flate {
            continue;
        }
        match stream.decompressed_content_with_limit(MAX_DECODED_PER_STREAM) {
            Ok(decoded) => {
                total += decoded.len();
                if total > MAX_DECODED_TOTAL {
                    return false;
                }
            }
            // Over the per-stream cap, or undecodable: either way the
            // production pipeline cannot expand this stream usefully.
            Err(_) => return false,
        }
    }
    true
}

fuzz_target!(|data: &[u8]| {
    if data.is_empty() || data.len() > 4 * 1024 * 1024 {
        return;
    }
    if !decoded_within_budget(data) {
        return;
    }
    // Last byte selects a bounded iteration count (zopfli is super-linear;
    // unbounded iterations would starve the campaign).
    let iters = 1 + (data[data.len() - 1] % 5) as i32;
    let mut out: *mut u8 = std::ptr::null_mut();
    let mut out_len: i64 = 0;
    unsafe {
        jpdfium_rust::jpdfium_rust_compress_pdf(
            data.as_ptr(),
            data.len() as i64,
            &mut out,
            &mut out_len,
            iters,
        );
        if !out.is_null() {
            jpdfium_rust::jpdfium_rust_free(out);
        }
    }
});
