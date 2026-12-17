// The calc command prints 6 / 3 + 1.
package main

import (
	"fmt"

	"example.com/calc/calc"
)

func compute() int {
	q, err := calc.Divide(6, 3)
	if err != nil {
		return -1
	}
	return calc.Add(q, 1)
}

func main() {
	fmt.Println(compute())
}
