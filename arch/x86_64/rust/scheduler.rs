//! Weighted fair scheduling. One unit of wall time is one unit of virtual
//! time at nice 0. Keep the existing PID 1 and realtime policy boosts.
const WEIGHTS: [u32; 40] = [
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916, 9548, 7620, 6100, 4904,
    3906, 3121, 2501, 1991, 1586, 1277, 1024, 820, 655, 526, 423, 335, 272, 215, 172, 137, 110, 87,
    70, 56, 45, 36, 29, 23, 18, 15,
];

#[unsafe(no_mangle)]
pub extern "C" fn nexus_sched_vruntime(
    base: u64,
    elapsed: u64,
    nice: i32,
    policy: u32,
    pid: u32,
) -> u64 {
    let ceiling = match policy {
        1 | 2 | 6 => -15, // FIFO, RR, DEADLINE
        _ if pid == 1 => -10,
        _ => 19,
    };
    let nice = nice.max(-20).min(ceiling);
    if nice == 0 {
        return base.saturating_add(elapsed);
    }
    // Keep the divisor provably nonzero so the freestanding object needs no panic runtime.
    let weight = u64::from(WEIGHTS[(nice + 20) as usize]).max(1);
    let delta = match elapsed.checked_mul(1024) {
        Some(scaled) => scaled / weight,
        None => (elapsed / weight)
            .saturating_mul(1024)
            .saturating_add((elapsed % weight) * 1024 / weight),
    };
    base.saturating_add(delta)
}

// Only break equal-vruntime ties. Rank PIDs strictly after the last one
// first, then wrap to the lowest PID. The previous winner comes last.
#[unsafe(no_mangle)]
pub extern "C" fn nexus_sched_prefer(candidate: u32, selected: u32, cursor: u32) -> u32 {
    let next = cursor.wrapping_add(1);
    u32::from(candidate.wrapping_sub(next) < selected.wrapping_sub(next))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ties_rotate_independently_of_queue_order() {
        for list in [
            [3, 5, 7],
            [7, 5, 3],
            [5, 3, 7],
            [3, 7, 5],
            [5, 7, 3],
            [7, 3, 5],
        ] {
            let mut cursor = 0;
            for expected in [3, 5, 7, 3, 5, 7] {
                cursor = list
                    .into_iter()
                    .reduce(|best, pid| {
                        if nexus_sched_prefer(pid, best, cursor) != 0 {
                            pid
                        } else {
                            best
                        }
                    })
                    .unwrap();
                assert_eq!(cursor, expected);
            }
        }
        assert_eq!(nexus_sched_prefer(0, u32::MAX, u32::MAX), 1);
        assert_eq!(nexus_sched_prefer(4, 4, 1), 0);
    }

    #[test]
    fn weights_and_boosts() {
        assert_eq!(nexus_sched_vruntime(10, 123, 0, 0, 2), 133);
        assert_eq!(nexus_sched_vruntime(0, 9548, 19, 0, 1), 1024);
        for policy in [1, 2, 6] {
            assert_eq!(nexus_sched_vruntime(0, 29154, 0, policy, 1), 1024);
            assert_eq!(nexus_sched_vruntime(0, 88761, -20, policy, 2), 1024);
        }
        for (index, &weight) in WEIGHTS.iter().enumerate() {
            for elapsed in [0, 1, 999999, 6000000, u64::MAX / 1024, u64::MAX] {
                let expected =
                    (u128::from(elapsed) * 1024 / u128::from(weight) + 7).min(u128::from(u64::MAX));
                assert_eq!(
                    nexus_sched_vruntime(7, elapsed, index as i32 - 20, 0, 2),
                    expected as u64
                );
            }
        }
    }
}
