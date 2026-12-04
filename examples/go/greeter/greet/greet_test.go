package greet

import (
	"testing"

	"github.com/google/go-cmp/cmp"
)

func TestHello(t *testing.T) {
	if got := Hello("jolt"); got != "Hello, Jolt!" {
		t.Errorf("Hello(jolt) = %q", got)
	}
}

func TestHelloEmpty(t *testing.T) {
	if got := Hello(""); got != "Hello!" {
		t.Errorf("Hello() = %q", got)
	}
}

func TestAll(t *testing.T) {
	want := []string{"Hello, Ada!", "Hello, Bob!"}
	if diff := cmp.Diff(want, All([]string{"ada", "bob"})); diff != "" {
		t.Errorf("All mismatch (-want +got):\n%s", diff)
	}
}
