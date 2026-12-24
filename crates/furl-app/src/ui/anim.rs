//! Time-based values. There is no list of running animations: whoever paints a moving value asks the canvas for another
//! frame, so when nothing moves nothing is scheduled.
use std::cell::Cell;

thread_local!(static ENABLED: Cell<bool> = const { Cell::new(true) });
/// The "animation effects" setting of Windows.
pub fn motion_enabled() -> bool {
    ENABLED.get()
}
pub fn enable_motion(on: bool) {
    ENABLED.set(on);
}

// seconds
pub const HOVER: f64 = 0.09;
pub const MENU: f64 = 0.12;
pub const VIEW: f64 = 0.22;
/// How far things rise into place, in DIPs.
pub const RISE: f32 = 12.0;

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum Ease {
    #[default]
    Out,
    InOut,
    Linear,
}
pub fn ease(kind: Ease, t: f32) -> f32 {
    let t = t.clamp(0.0, 1.0);
    let left = 1.0 - t;
    match kind {
        Ease::Linear => t,
        Ease::InOut if t < 0.5 => 4.0 * t * t * t,
        Ease::InOut => 1.0 - 4.0 * left * left * left,
        Ease::Out => 1.0 - left * left * left,
    }
}

/// A number that moves to a target over a fixed time.
#[derive(Clone, Copy, Debug, Default)]
pub struct Fade {
    from: f32,
    to: f32,
    start: f64,
    seconds: f64,
    kind: Ease,
}
impl Fade {
    pub const fn new(v: f32) -> Self {
        Self { from: v, to: v, start: 0.0, seconds: 0.0, kind: Ease::Out }
    }
    pub fn at(&self, now: f64) -> f32 {
        if self.seconds <= 0.0 {
            return self.to;
        }
        self.from + (self.to - self.from) * ease(self.kind, ((now - self.start) / self.seconds) as f32)
    }
    pub fn target(&self) -> f32 {
        self.to
    }
    pub fn moving(&self, now: f64) -> bool {
        self.seconds > 0.0 && now < self.start + self.seconds
    }
}
/// Fades live in cells: whoever paints or handles input only has a shared reference to its widget.
pub trait Moves {
    fn go(&self, target: f32, now: f64, seconds: f64) {
        self.go_with(target, now, seconds, Ease::Out);
    }
    fn go_with(&self, target: f32, now: f64, seconds: f64, kind: Ease);
    fn snap(&self, v: f32);
    fn at(&self, now: f64) -> f32;
    fn target(&self) -> f32;
    fn moving(&self, now: f64) -> bool;
}
impl Moves for Cell<Fade> {
    fn go_with(&self, target: f32, now: f64, seconds: f64, kind: Ease) {
        let f = self.get();
        if target == f.to && (!f.moving(now) || f.seconds == seconds) {
            return;
        }
        let seconds = if motion_enabled() { seconds } else { 0.0 };
        self.set(Fade { from: f.at(now), to: target, start: now, seconds, kind });
    }
    fn snap(&self, v: f32) {
        self.set(Fade::new(v));
    }
    fn at(&self, now: f64) -> f32 {
        self.get().at(now)
    }
    fn target(&self) -> f32 {
        self.get().target()
    }
    fn moving(&self, now: f64) -> bool {
        self.get().moving(now)
    }
}

/// A number that chases its target and never overshoots; the target may move all the time (scrolling, progress).
#[derive(Clone, Copy, Debug)]
pub struct Glide {
    value: f64,
    target: f64,
    time: f64,
    rate: f64,
}
impl Default for Glide {
    fn default() -> Self {
        Self::new(18.0)
    }
}
impl Glide {
    pub const fn new(rate: f64) -> Self {
        Self { value: 0.0, target: 0.0, time: 0.0, rate }
    }
    pub fn to(&mut self, target: f64) {
        self.target = target;
    }
    pub fn snap(&mut self, v: f64) {
        self.value = v;
        self.target = v;
        self.time = 0.0;
    }
    pub fn value(&self) -> f64 {
        self.value
    }
    pub fn target(&self) -> f64 {
        self.target
    }
    /// Moves to `now`; returns true while still under way.
    pub fn step(&mut self, now: f64, close_enough: f64) -> bool {
        let dt = if self.time > 0.0 { (now - self.time).clamp(0.0, 0.05) } else { 1.0 / 60.0 };
        self.time = now;
        if !motion_enabled() {
            self.value = self.target;
        }
        self.value += (self.target - self.value) * (1.0 - (-dt * self.rate).exp());
        if (self.target - self.value).abs() > close_enough {
            return true;
        }
        self.value = self.target;
        self.time = 0.0;
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fades() {
        let f = Cell::new(Fade::default());
        f.go(1.0, 10.0, 0.1);
        assert_eq!(f.at(10.0), 0.0);
        assert!(f.at(10.05) > 0.5 && f.at(10.05) < 1.0 && f.moving(10.05));
        assert_eq!((f.at(10.2), f.moving(10.2)), (1.0, false));
        f.go(0.0, 10.05, 0.1); // turns around without a jump
        assert!(f.at(10.05) > 0.5);
        f.snap(0.3);
        assert_eq!((f.at(0.0), f.target()), (0.3, 0.3));
        assert_eq!((ease(Ease::InOut, 0.5), ease(Ease::Linear, 2.0)), (0.5, 1.0));
    }

    #[test]
    fn glides() {
        let mut g = Glide::default();
        g.to(100.0);
        let (mut now, mut last) = (1.0, 0.0);
        while g.step(now, 0.1) {
            assert!(g.value() > last && g.value() < 100.0);
            last = g.value();
            now += 1.0 / 60.0;
        }
        assert_eq!(g.value(), 100.0);
        assert!(now < 2.0);
    }
}
