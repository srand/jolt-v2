// Package calc is the Go counterpart of cxx/src/calc.cpp.
package calc

import "errors"

// Add returns a + b.
func Add(a, b int) int {
	return a + b
}

// Divide returns a / b, or an error when b is zero.
func Divide(a, b int) (int, error) {
	if b == 0 {
		return 0, errors.New("division by zero")
	}
	return a / b, nil
}

// Power returns base to the power exp. No test calls it.
func Power(base, exp int) int {
	r := 1
	for i := 0; i < exp; i++ {
		r *= base
	}
	return r
}
