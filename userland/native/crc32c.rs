// Raw, incremental CRC32C for the host ext4 and JBD2 tools. The caller
// supplies the register state, so neither end is complemented here.

const TABLE: [u32; 256] = {
    let mut table = [0; 256];
    let mut i = 0;
    while i < 256 {
        let mut c = i as u32;
        let mut bit = 0;
        while bit < 8 {
            c = (c >> 1) ^ if c & 1 != 0 { 0x82f6_3b78 } else { 0 };
            bit += 1;
        }
        table[i] = c;
        i += 1;
    }
    table
};

fn portable(mut crc: u32, bytes: &[u8]) -> u32 {
    for &byte in bytes {
        crc = TABLE[usize::from(crc as u8 ^ byte)] ^ (crc >> 8);
    }
    crc
}

#[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
#[cfg_attr(target_arch = "x86_64", target_feature(enable = "sse4.2"))]
#[cfg_attr(target_arch = "aarch64", target_feature(enable = "crc"))]
unsafe fn hardware(mut crc: u32, bytes: &[u8]) -> u32 {
    let (words, tail) = bytes.as_chunks::<8>();
    for word in words {
        let value = u64::from_le_bytes(*word);
        #[cfg(target_arch = "x86_64")]
        {
            crc = std::arch::x86_64::_mm_crc32_u64(u64::from(crc), value) as u32;
        }
        #[cfg(target_arch = "aarch64")]
        {
            crc = std::arch::aarch64::__crc32cd(crc, value);
        }
    }
    portable(crc, tail)
}

/// # Safety
/// For nonzero `len`, `data` must point to `len` readable, immutable bytes
/// in a single allocation for this call. The length must fit in isize.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ext4_crc32c(seed: u32, data: *const u8, len: usize) -> u32 {
    if len == 0 {
        return seed;
    }
    // SAFETY: ext4lib passes a Python bytes object and its exact length.
    let bytes = unsafe { std::slice::from_raw_parts(data, len) };
    #[cfg(target_arch = "x86_64")]
    let supported = std::is_x86_feature_detected!("sse4.2");
    #[cfg(target_arch = "aarch64")]
    let supported = std::arch::is_aarch64_feature_detected!("crc");
    #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
    if supported {
        // SAFETY: the host supports the target feature selected above.
        return unsafe { hardware(seed, bytes) };
    }
    portable(seed, bytes)
}

#[test]
fn dispatch_matches_portable_for_unaligned_input() {
    let data: Vec<u8> = (0..=255).cycle().take(4097).collect();
    for len in (0..32).chain([255, 256, 1020, 4084, 4096]) {
        let bytes = &data[1..1 + len];
        // SAFETY: the slice stays alive and unchanged for the call.
        let result = unsafe { ext4_crc32c(0x1234_5678, bytes.as_ptr(), bytes.len()) };
        assert_eq!(result, portable(0x1234_5678, bytes), "length {len}");
    }
}
