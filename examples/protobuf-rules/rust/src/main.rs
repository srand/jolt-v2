//! Encodes a HelloRequest with prost and decodes it again.

use prost::Message;

// prost writes one file per protobuf package: greeter.rs. The program
// doesn't use HelloReply.
#[allow(dead_code)]
mod greeter {
    include!(concat!(env!("JOLT_GENERATED_DIR"), "/greeter.rs"));
}

fn main() {
    let name = std::env::args().nth(1).unwrap_or_else(|| "world".to_string());
    let req = greeter::HelloRequest {
        person: Some(greeter::Person { name, visits: 3 }),
    };
    let wire = req.encode_to_vec();
    let decoded = greeter::HelloRequest::decode(wire.as_slice()).expect("decodes");
    let person = decoded.person.unwrap_or_default();
    println!("{} bytes on the wire\nHello, {}! (visit {})", wire.len(), person.name, person.visits);
}
