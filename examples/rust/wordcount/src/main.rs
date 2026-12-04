//! Prints the number of words of its arguments.

use wordcount::{count, describe};

fn main() {
    let text = std::env::args().skip(1).collect::<Vec<_>>().join(" ");
    println!("{}", describe(count(&text)));
}
