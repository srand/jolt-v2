//! Builds a Monster with the generated Rust code and reads it back.

#[allow(dead_code, unused_imports, clippy::all)]
mod generated {
    include!(concat!(env!("JOLT_GENERATED_DIR"), "/monster_generated.rs"));
}

use generated::game::{root_as_monster, Monster, MonsterArgs, Vec2};

fn main() {
    let mut b = flatbuffers::FlatBufferBuilder::new();
    let name = b.create_string("orc");
    let pos = Vec2::new(1.5, -2.0);
    let m = Monster::create(&mut b, &MonsterArgs { name: Some(name), hp: 80, pos: Some(&pos) });
    b.finish(m, None);

    let data = b.finished_data();
    let m = root_as_monster(data).expect("a valid Monster");
    let pos = m.pos().expect("a position");
    println!("{} bytes: {} hp {} at ({}, {})", data.len(), m.name().unwrap_or(""), m.hp(), pos.x(), pos.y());
}
