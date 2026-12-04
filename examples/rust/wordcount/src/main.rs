//! Prints the number of words of its arguments.

/// The number of whitespace-separated words in text.
fn count(text: &str) -> usize {
    text.split_whitespace().count()
}

/// "<n> word(s)", formatted with the itoa crate.
fn describe(n: usize) -> String {
    let mut buf = itoa::Buffer::new();
    let digits = buf.format(n);
    if n == 1 {
        format!("{digits} word")
    } else {
        format!("{digits} words")
    }
}

fn main() {
    let text = std::env::args().skip(1).collect::<Vec<_>>().join(" ");
    println!("{}", describe(count(&text)));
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
