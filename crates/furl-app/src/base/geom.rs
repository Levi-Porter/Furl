//! Points and rectangles in device-independent pixels. Layout code cuts strips off a rectangle, which keeps it short:
//! `let header = page.cut_top(56.0, 12.0)` takes 56 high plus a gap of 12.

#[derive(Clone, Copy, PartialEq, Debug, Default)]
pub struct Point {
    pub x: f32,
    pub y: f32,
}
pub const fn point(x: f32, y: f32) -> Point {
    Point { x, y }
}

#[derive(Clone, Copy, PartialEq, Debug, Default)]
pub struct Size {
    pub w: f32,
    pub h: f32,
}
pub const fn size(w: f32, h: f32) -> Size {
    Size { w, h }
}

#[derive(Clone, Copy, PartialEq, Debug, Default)]
pub struct Rect {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
}
pub const fn rect(x: f32, y: f32, w: f32, h: f32) -> Rect {
    Rect { x, y, w, h }
}
impl Rect {
    pub fn right(&self) -> f32 {
        self.x + self.w
    }
    pub fn bottom(&self) -> f32 {
        self.y + self.h
    }
    pub fn centre(&self) -> Point {
        point(self.x + self.w / 2.0, self.y + self.h / 2.0)
    }
    pub fn is_empty(&self) -> bool {
        self.w <= 0.0 || self.h <= 0.0
    }
    pub fn contains(&self, p: Point) -> bool {
        p.x >= self.x && p.x < self.x + self.w && p.y >= self.y && p.y < self.y + self.h
    }
    pub fn inset(&self, d: f32) -> Rect {
        self.inset_by(d, d)
    }
    pub fn inset_by(&self, dx: f32, dy: f32) -> Rect {
        rect(self.x + dx, self.y + dy, self.w - 2.0 * dx, self.h - 2.0 * dy)
    }
    pub fn moved(&self, dx: f32, dy: f32) -> Rect {
        rect(self.x + dx, self.y + dy, self.w, self.h)
    }
    pub fn widened(&self, by: f32) -> Rect {
        rect(self.x, self.y, self.w + by, self.h)
    }
    /// A box of the given size in the middle of this one.
    pub fn middle(&self, w: f32, h: f32) -> Rect {
        rect(self.x + (self.w - w) / 2.0, self.y + (self.h - h) / 2.0, w, h)
    }
    pub fn intersected(&self, o: &Rect) -> Rect {
        let (l, t) = (self.x.max(o.x), self.y.max(o.y));
        rect(l, t, (self.right().min(o.right()) - l).max(0.0), (self.bottom().min(o.bottom()) - t).max(0.0))
    }

    // Cut a strip off one side, plus an optional gap, and return the strip.
    pub fn cut_top(&mut self, n: f32, gap: f32) -> Rect {
        let high = self.h.max(0.0);
        let r = rect(self.x, self.y, self.w, n.clamp(0.0, high));
        let used = high.min(n + gap);
        self.y += used;
        self.h -= used;
        r
    }
    pub fn cut_bottom(&mut self, n: f32, gap: f32) -> Rect {
        let high = self.h.max(0.0);
        let took = n.clamp(0.0, high);
        let r = rect(self.x, self.y + self.h - took, self.w, took);
        self.h -= high.min(n + gap);
        r
    }
    pub fn cut_left(&mut self, n: f32, gap: f32) -> Rect {
        let wide = self.w.max(0.0);
        let r = rect(self.x, self.y, n.clamp(0.0, wide), self.h);
        let used = wide.min(n + gap);
        self.x += used;
        self.w -= used;
        r
    }
    pub fn cut_right(&mut self, n: f32, gap: f32) -> Rect {
        let wide = self.w.max(0.0);
        let took = n.clamp(0.0, wide);
        let r = rect(self.x + self.w - took, self.y, took, self.h);
        self.w -= wide.min(n + gap);
        r
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cutting() {
        let mut r = rect(10.0, 20.0, 100.0, 50.0);
        assert_eq!(r.cut_top(10.0, 5.0), rect(10.0, 20.0, 100.0, 10.0));
        assert_eq!(r, rect(10.0, 35.0, 100.0, 35.0));
        assert_eq!(r.cut_right(20.0, 0.0), rect(90.0, 35.0, 20.0, 35.0));
        assert_eq!(r.cut_left(200.0, 4.0), rect(10.0, 35.0, 80.0, 35.0));
        assert!(r.is_empty());
        assert_eq!(r.cut_bottom(5.0, 0.0), rect(90.0, 65.0, 0.0, 5.0));
        let mut flat = rect(0.0, 0.0, 10.0, -5.0);
        assert_eq!(flat.cut_top(3.0, 1.0).h, 0.0);
    }

    #[test]
    fn combining() {
        let (a, b) = (rect(0.0, 0.0, 10.0, 10.0), rect(5.0, 5.0, 10.0, 10.0));
        assert_eq!(a.intersected(&b), rect(5.0, 5.0, 5.0, 5.0));
        assert!(a.contains(point(0.0, 9.9)) && !a.contains(point(10.0, 5.0)));
        assert_eq!(a.middle(4.0, 2.0), rect(3.0, 4.0, 4.0, 2.0));
    }
}
