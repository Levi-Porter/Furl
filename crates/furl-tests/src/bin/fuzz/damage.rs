//! Numbers and bytes that code tends to get wrong.
use furl_engine::base::bytes::{ByteReader, ByteWriter};
use furl_tests::Rng;

use crate::watch::note;

/// 0 if there is nothing to choose from.
pub fn below(rng: &mut Rng, n: usize) -> usize {
    if n == 0 { 0 } else { rng.below(n) }
}

pub fn odd_number(old: u64, rng: &mut Rng) -> u64 {
    match rng.below(12) {
        0 => 0,
        1 => 1,
        2 => old.wrapping_add(1),
        3 => old.wrapping_sub(1),
        4 => old.wrapping_mul(2),
        5 => old / 2,
        6 => 1 << rng.below(64),
        7 => (1 << rng.below(64)) - 1,
        8 => {
            let v = rng.number();
            v >> rng.below(64)
        }
        9 => old.wrapping_add(rng.below(64) as u64),
        10 => old.wrapping_sub(rng.below(64) as u64),
        _ => old ^ 1 << rng.below(24),
    }
}
/// Takes the number at (or around) a place for one of variable length and replaces it.
fn spoil_number(b: &mut Vec<u8>, mut at: usize, rng: &mut Rng) {
    while at != 0 && b[at - 1] & 0x80 != 0 {
        at -= 1;
    }
    let mut r = ByteReader::new(&b[at..]);
    let v = r.number();
    let end = if r.ok() { b.len() - r.left() } else { b.len().min(at + 10) };
    let odd = odd_number(v, rng);
    note(format!("number at {at}: {v} -> {odd}"));
    let mut w = ByteWriter::new();
    w.number(odd);
    b.splice(at..end, w.into_data());
}
pub fn spoil_bytes(b: &mut Vec<u8>, rng: &mut Rng) {
    if b.is_empty() {
        note("one byte instead of none");
        b.push(rng.number() as u8);
        return;
    }
    // sizes and counts are in front
    let front = if rng.one_in(2) { b.len() } else { b.len().min(40) };
    let at = rng.below(front);
    let most = if rng.one_in(3) { 300 } else { 4 };
    let n = (b.len() - at).min(1 + rng.below(most));
    match rng.below(10) {
        0..=2 => {
            note(format!("bit flipped at {at}"));
            b[at] ^= 1 << rng.below(8);
        }
        3 => {
            note(format!("{n} bytes set at {at}"));
            b[at..at + n].fill(*rng.pick(&[0, 1, 0x7f, 0x80, 0xfe, 0xff]));
        }
        4 => {
            note(format!("{n} random bytes at {at}"));
            b[at..at + n].fill_with(|| rng.number() as u8);
        }
        5 => {
            note(format!("{n} bytes gone at {at}"));
            b.drain(at..at + n);
        }
        6 => {
            note(format!("{n} bytes more at {at}"));
            b.splice(at..at, vec![rng.number() as u8; n]);
        }
        7 => {
            let from = rng.below(b.len() - n + 1);
            note(format!("{n} bytes copied from {from} to {at}"));
            b.copy_within(from..from + n, at);
        }
        8 if rng.one_in(4) => {
            note(format!("cut off at {at}"));
            b.truncate(at);
        }
        _ => spoil_number(b, at, rng),
    }
}
