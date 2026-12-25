package main

import "fmt"

type Node struct {
	val  int32
	next *Node
}

func buildList(n int32) *Node {
	var head *Node = nil
	for i := int32(0); i < n; i = i + 1 {
		head = &Node{
			val:  i,
			next: head,
		}
	}
	return head
}

func main() {
	temp := buildList(5000000)

	live := buildList(1000000)
	fmt.Printf("Head value: %d\n", live.val)
	_ = temp

	fmt.Printf("Head value: %d\n", temp.val)

	temp = nil
}
