// Command monster builds a Monster with the generated Go code and reads it
// back.
package main

import (
	"fmt"

	flatbuffers "github.com/google/flatbuffers/go"

	"example.com/monster/game"
)

func main() {
	b := flatbuffers.NewBuilder(0)
	name := b.CreateString("orc")
	game.MonsterStart(b)
	game.MonsterAddName(b, name)
	game.MonsterAddHp(b, 80)
	game.MonsterAddPos(b, game.CreateVec2(b, 1.5, -2))
	b.Finish(game.MonsterEnd(b))

	m := game.GetRootAsMonster(b.FinishedBytes(), 0)
	pos := m.Pos(nil)
	fmt.Printf("%d bytes: %s hp %d at (%g, %g)\n", len(b.FinishedBytes()), m.Name(), m.Hp(), pos.X(), pos.Y())
}
