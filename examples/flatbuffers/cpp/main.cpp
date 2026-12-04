#include <iostream>

#include "monster_generated.h"

int main() {
    flatbuffers::FlatBufferBuilder b;
    game::Vec2 pos(1.5f, -2.0f);
    b.Finish(game::CreateMonster(b, b.CreateString("orc"), 80, &pos));

    const game::Monster* m = game::GetMonster(b.GetBufferPointer());
    std::cout << b.GetSize() << " bytes: " << m->name()->str() << " hp " << m->hp() << " at (" << m->pos()->x() << ", "
              << m->pos()->y() << ")\n";
    return 0;
}
