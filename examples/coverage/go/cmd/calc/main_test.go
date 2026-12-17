package main

import "testing"

// Only the command has tests: they reach Add and Divide of package calc,
// but neither its division by zero nor Power.
func TestCompute(t *testing.T) {
	if got := compute(); got != 3 {
		t.Fatalf("compute() = %d, want 3", got)
	}
}
