// ext4 htree directory keys. Versions 0..2 sign-extend name bytes;
// versions 3..5 use the corresponding unsigned variants.
use std::num::Wrapping as W;

fn character(byte: u8, signed: bool) -> W<u32> {
    W(if signed {
        byte as i8 as u32
    } else {
        byte as u32
    })
}

// ext4 pads each block with the remaining name length, including later blocks.
fn words<const N: usize>(name: &[u8], signed: bool) -> [W<u32>; N] {
    let len = name.len() as u32;
    let pad = len | (len << 8);
    let mut block = [W(pad | (pad << 16)); N];
    for (word, chunk) in block.iter_mut().zip(name.chunks(4)) {
        for &byte in chunk {
            *word = (*word << 8) + character(byte, signed);
        }
    }
    block
}

fn legacy(name: &[u8], signed: bool) -> u32 {
    let (mut a, mut b) = (W(0x12a3fe2d), W(0x37abe8f9));
    for &byte in name {
        let mut h = b + (a ^ (character(byte, signed) * W(7152373)));
        if h.0 & 0x80000000 != 0 {
            h -= W(0x7fffffff);
        }
        (a, b) = (h, a);
    }
    a.0 << 1
}

fn half_md4(state: &mut [W<u32>; 4], input: [W<u32>; 8]) {
    let [mut a, mut b, mut c, mut d] = *state;
    let rounds = [
        ([0, 1, 2, 3, 4, 5, 6, 7], [3, 7, 11, 19], W(0)),
        ([1, 3, 5, 7, 0, 2, 4, 6], [3, 5, 9, 13], W(0x5a827999)),
        ([3, 7, 2, 6, 1, 5, 0, 4], [3, 9, 11, 15], W(0x6ed9eba1)),
    ];
    for (round, (order, shifts, k)) in rounds.into_iter().enumerate() {
        for (i, index) in order.into_iter().enumerate() {
            let f = match round {
                0 => d ^ (b & (c ^ d)),
                1 => (b & c) | ((b ^ c) & d),
                _ => b ^ c ^ d,
            };
            let next = (a + f + input[index] + k).0.rotate_left(shifts[i % 4]);
            (a, b, c, d) = (d, W(next), b, c);
        }
    }
    for (word, delta) in state.iter_mut().zip([a, b, c, d]) {
        *word += delta;
    }
}

fn tea(state: &mut [W<u32>; 4], [a, b, c, d]: [W<u32>; 4]) {
    let (mut x, mut y, mut sum) = (state[0], state[1], W(0));
    for _ in 0..16 {
        sum += W(0x9e3779b9);
        x += ((y << 4) + a) ^ (y + sum) ^ ((y >> 5) + b);
        y += ((x << 4) + c) ^ (x + sum) ^ ((x >> 5) + d);
    }
    state[0] += x;
    state[1] += y;
}

fn key(mut name: &[u8], version: u32, seed: [u32; 4]) -> (u32, u32) {
    let signed = version < 3;
    let mut state = seed.map(W);
    let (major, minor) = match version % 3 {
        0 => (legacy(name, signed), 0),
        1 => {
            while !name.is_empty() {
                half_md4(&mut state, words(name, signed));
                name = &name[name.len().min(32)..];
            }
            (state[1].0, state[2].0)
        }
        _ => {
            while !name.is_empty() {
                tea(&mut state, words(name, signed));
                name = &name[name.len().min(16)..];
            }
            (state[0].0, state[1].0)
        }
    };
    // Bit zero marks a continuation leaf. The last even key is reserved.
    ((major & !1).min(0xffff_fffc), minor)
}

/// Returns the major key in the high 32 bits and the minor key in the low 32.
///
/// # Safety
/// The caller must supply a valid, immutable name buffer of `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ext4_dirhash(
    name: *const u8,
    len: usize,
    version: u32,
    a: u32,
    b: u32,
    c: u32,
    d: u32,
) -> u64 {
    // SAFETY: Python holds the bytes object alive across this call.
    let bytes = unsafe { std::slice::from_raw_parts(name, len) };
    let (major, minor) = key(bytes, version, [a, b, c, d]);
    (u64::from(major) << 32) | u64::from(minor)
}
