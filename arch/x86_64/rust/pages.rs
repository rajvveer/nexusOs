//! Read-only search of a physical memory zone while C holds the allocator lock.

/// Find the first contiguous run at or above the hint, then try earlier starts.
/// Each count is read at most once. A run may span the hint, but never the zone end.
fn first_fit(refs: &[u32], hint: usize, needed: usize) -> Option<usize> {
    let (before, after) = refs.split_at_checked(hint)?;
    if needed == 1 {
        return after
            .iter()
            .position(|&n| n == 0)
            .map(|i| hint + i)
            .or_else(|| before.iter().position(|&n| n == 0));
    }

    let mut leading = after.len();
    let mut run = 0;
    for (i, &count) in after.iter().enumerate() {
        if count != 0 {
            leading = leading.min(i);
            run = 0;
        } else {
            run += 1;
            if run == needed {
                return Some(hint + i + 1 - run);
            }
        }
    }

    run = 0;
    for (i, &count) in before.iter().enumerate() {
        if count != 0 {
            run = 0;
        } else {
            run += 1;
            if run == needed {
                return Some(i + 1 - run);
            }
        }
    }
    // Join only the free frames immediately on either side of the hint.
    (run + leading >= needed).then_some(hint - run)
}

/// Return the zone-relative index, or u32::MAX if no run fits.
///
/// # Safety
/// A non-null `refs` must point to a single aligned array of `pages` initialized
/// reference counts. The caller must prevent writes for the duration of the call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nexus_find_frames(
    refs: *const u32,
    pages: u32,
    reserved: u32,
    hint: u32,
    needed: u32,
) -> u32 {
    if refs.is_null() || needed == 0 || reserved > pages || needed > pages - reserved {
        return u32::MAX;
    }
    // If the suffix is too short, every possible start precedes the hint.
    let hint = if hint < reserved || hint > pages - needed {
        reserved
    } else {
        hint
    };
    // SAFETY: see the caller contract. On x86-64 even u32::MAX counts fit in isize bytes.
    let refs = unsafe { core::slice::from_raw_parts(refs, pages as usize) };
    let Some(usable) = refs.get(reserved as usize..) else {
        return u32::MAX;
    };
    match first_fit(usable, (hint - reserved) as usize, needed as usize) {
        Some(i) => reserved + i as u32,
        None => u32::MAX,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn find(refs: &[u32], reserved: u32, hint: u32, needed: u32) -> u32 {
        // SAFETY: the shared slice is valid throughout the call.
        unsafe { nexus_find_frames(refs.as_ptr(), refs.len() as u32, reserved, hint, needed) }
    }

    fn reference(refs: &[u32], reserved: u32, hint: u32, needed: u32) -> u32 {
        let pages = refs.len() as u32;
        (hint.max(reserved)..pages)
            .chain(reserved..hint.min(pages))
            .find(|&i| {
                needed != 0
                    && i + needed <= pages
                    && refs[i as usize..(i + needed) as usize]
                        .iter()
                        .all(|&n| n == 0)
            })
            .unwrap_or(u32::MAX)
    }

    #[test]
    fn wraps_search_order_but_not_physical_addresses() {
        assert_eq!(find(&[0, 0, 0, 1, 0, 0], 0, 2, 2), 4);
        assert_eq!(find(&[1, 0, 0, 0, 1, 0], 0, 3, 3), 1);
        assert_eq!(find(&[0, 1, 1, 0], 0, 2, 2), u32::MAX);
        assert_eq!(find(&[0, 0, u32::MAX, 0], 1, 0, 2), u32::MAX);
    }

    #[test]
    fn handles_extreme_inputs() {
        let refs = [0, 0, 0];
        assert_eq!(find(&refs, 1, u32::MAX, 2), 1);
        assert_eq!(find(&refs, u32::MAX, 0, 1), u32::MAX);
        assert_eq!(find(&refs, 1, 2, u32::MAX), u32::MAX);
        assert_eq!(find(&refs, 0, 0, 0), u32::MAX);
        // SAFETY: a null pointer is explicitly permitted and rejected before access.
        assert_eq!(
            unsafe { nexus_find_frames(core::ptr::null(), 1, 0, 0, 1) },
            u32::MAX
        );
    }

    #[test]
    fn matches_first_fit_for_every_small_zone() {
        for pages in 0..=8u32 {
            for mask in 0..(1u32 << pages) {
                let zone: [u32; 8] = core::array::from_fn(|i| mask & (1 << i));
                let refs = &zone[..pages as usize];
                for reserved in 0..=pages + 1 {
                    for hint in 0..=pages + 1 {
                        for needed in 0..=pages + 1 {
                            assert_eq!(
                                find(refs, reserved, hint, needed),
                                reference(refs, reserved, hint, needed),
                                "{refs:?}, reserved={reserved}, hint={hint}, needed={needed}"
                            );
                        }
                    }
                }
            }
        }
    }
}
