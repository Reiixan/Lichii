//go:build race

package main

// The race detector's own memory counts towards the reader's limit.
func init() { readerMemory = 3 << 30 }
