//! Small helpers shared by the filter for programs.

/// Fibonacci hashing: the top `bits` bits of a multiplicative hash.
#[inline(always)]
pub const fn hash(x: u64, bits: u32) -> u32 {
    (x.wrapping_mul(0x9e37_79b9_7f4a_7c15) >> (64 - bits)) as u32
}
/// Number of significant bits, 0 for 0.
#[inline(always)]
pub const fn bit_width(x: u32) -> u32 {
    32 - x.leading_zeros()
}
/// All ones for true. For choices that depend on unpredictable data: compilers like to turn `if` into branches.
#[inline(always)]
pub const fn mask(b: bool) -> u32 {
    (b as u32).wrapping_neg()
}
#[inline(always)]
pub const fn select(mask: u32, yes: u32, no: u32) -> u32 {
    no ^ ((no ^ yes) & mask)
}
