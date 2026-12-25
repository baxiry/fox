package main

type User struct {
	name    string
	age     int
	padding [256]int // 2KB fixed array inside the struct
}

var sink *User

//go:noinline
func newUser(i int) *User {
	return &User{name: "Test", age: i}
}

func main() {
	for i := 0; i < 1000000; i++ {
		sink = newUser(i)
	}
}
