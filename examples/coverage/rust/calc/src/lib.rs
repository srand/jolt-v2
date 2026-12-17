//! The Rust counterpart of cxx/src/calc.cpp.

/// Returns a + b.
pub fn add(a: i32, b: i32) -> i32 {
    a + b
}

/// Returns a / b, or None when b is zero.
pub fn divide(a: i32, b: i32) -> Option<i32> {
    if b == 0 {
        return None;
    }
    Some(a / b)
}

/// Returns base to the power exp. No test calls it.
pub fn power(base: i32, exp: u32) -> i32 {
    let mut r = 1;
    for _ in 0..exp {
        r *= base;
    }
    r
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn adds() {
        assert_eq!(add(2, 3), 5);
    }

    #[test]
    fn divides() {
        assert_eq!(divide(6, 3), Some(2));
    }
}
