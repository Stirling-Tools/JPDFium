#![no_main]

use libfuzzer_sys::fuzz_target;


fuzz_target!(|data: &[u8]| {
    if data.is_empty() || data.len() > 4 * 1024 * 1024 {
        return;
    }
    let mut out: *mut u8 = std::ptr::null_mut();
    let mut out_len: i64 = 0;
    unsafe {
        jpdfium_rust::jpdfium_rust_repair_lopdf(data.as_ptr(), data.len() as i64, &mut out, &mut out_len);
        if !out.is_null() {
            jpdfium_rust::jpdfium_rust_free(out);
        }
    }
});
