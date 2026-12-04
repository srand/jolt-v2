// Command inventory builds an Item with the code generated into the
// package item of this module and reads it back.
package main

import (
	"fmt"

	flatbuffers "github.com/google/flatbuffers/go"

	"example.com/inventory/item"
)

func main() {
	b := flatbuffers.NewBuilder(0)
	name := b.CreateString("potion")
	item.ItemStart(b)
	item.ItemAddName(b, name)
	item.ItemAddCount(b, 3)
	b.Finish(item.ItemEnd(b))

	it := item.GetRootAsItem(b.FinishedBytes(), 0)
	fmt.Printf("%d bytes: %d x %s\n", len(b.FinishedBytes()), it.Count(), it.Name())
}
