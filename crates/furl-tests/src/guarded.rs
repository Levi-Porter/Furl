//! Memory with guards around it.

/// Bytes, behind them exactly the slack that a codec may use, and guards on both sides that nobody may touch.
pub struct Guarded {
    data: Vec<u8>,
    size: usize,
    slack: usize,
}
impl Guarded {
    const GUARD: usize = 256;
    const MARK: u8 = 0xa7;
    pub fn new(size: usize, slack: usize) -> Self {
        Self { data: vec![Self::MARK; 2 * Self::GUARD + size + slack], size, slack }
    }
    pub fn of(content: &[u8], slack: usize) -> Self {
        let mut g = Self::new(content.len(), slack);
        g.data[Self::GUARD..][..content.len()].copy_from_slice(content);
        g
    }
    pub fn ptr(&self) -> *const u8 {
        self.bytes().as_ptr()
    }
    pub fn mut_ptr(&mut self) -> *mut u8 {
        // of the whole, so that the slack belongs to it
        self.data.as_mut_ptr().wrapping_add(Self::GUARD)
    }
    pub fn bytes(&self) -> &[u8] {
        &self.data[Self::GUARD..][..self.size]
    }
    /// Panics if somebody has been where nobody may be. Returns the bytes.
    #[track_caller]
    pub fn intact(&self, what: &str) -> &[u8] {
        let (front, rest) = self.data.split_at(Self::GUARD);
        let behind = &rest[self.size + self.slack..];
        assert!(front.iter().chain(behind).all(|b| *b == Self::MARK), "{what}: wrote outside of {} bytes", self.size);
        self.bytes()
    }
}
