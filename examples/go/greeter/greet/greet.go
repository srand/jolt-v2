// Package greet makes greetings.
package greet

import "strings"

// Hello greets name, with its first letter in upper case.
func Hello(name string) string {
	if name == "" {
		return "Hello!"
	}
	return "Hello, " + strings.ToUpper(name[:1]) + name[1:] + "!"
}

// All greets each of names.
func All(names []string) []string {
	out := make([]string, 0, len(names))
	for _, n := range names {
		out = append(out, Hello(n))
	}
	return out
}
