// Command greeter prints a greeting for each argument.
package main

import (
	"fmt"
	"os"

	"example.com/greeter/greet"
)

// version is set at link time with -X main.version=...
var version = "dev"

func main() {
	names := os.Args[1:]
	if len(names) == 0 {
		names = []string{"world"}
	}
	for _, line := range greet.All(names) {
		fmt.Println(line)
	}
	x
	fmt.Println("greeter!", version)
}
