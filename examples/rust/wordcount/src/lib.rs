//! Counts words, for the program in main.rs.

/// The number of whitespace-separated words in text.
///
/// ```
/// assert_eq!(wordcount::count("built with  Jolt"), 3);
/// ```
pub fn count(text: &str) -> usize {
    text.split_whitespace().count()
}

/// "<n> word(s)", formatted with the itoa crate.
pub fn describe(n: usize) -> String {
    let mut buf = itoa::Buffer::new();
    let digits = buf.format(n);
    if n == 1 {
        format!("{digits} word")
    } else {
        format!("{digits} words")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counts_words() {
        assert_eq!(count("built with  Jolt"), 3);
    }

    #[test]
    fn counts_nothing() {
        assert_eq!(count("   "), 0);
    }

    #[test]
    fn describes_one_word() {
        assert_eq!(describe(1), "1 word");
    }
}
