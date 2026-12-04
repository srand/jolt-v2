#include <iostream>

#include "squad_generated.h"

int main() {
    flatbuffers::FlatBufferBuilder b;
    army::Point archer_at(3, 4);
    army::Point knight_at(5, -1);
    auto units = b.CreateVector({army::CreateUnit(b, b.CreateString("archer"), &archer_at),
                                 army::CreateUnit(b, b.CreateString("knight"), &knight_at)});
    b.Finish(army::CreateSquad(b, b.CreateString("red"), units));

    const army::Squad* s = army::GetSquad(b.GetBufferPointer());
    std::cout << "squad " << s->name()->str() << ": " << s->units()->size() << " units\n";
    for (const army::Unit* u : *s->units()) {
        std::cout << "  " << u->name()->str() << " at (" << u->at()->x() << ", " << u->at()->y() << ")\n";
    }
    return 0;
}
