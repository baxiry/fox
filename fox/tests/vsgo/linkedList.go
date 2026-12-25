package main

import (
	"fmt"
	"runtime"
)

type Node struct {
	next  *Node
	value int64
}

func buildHotList(n int64) *Node {
	var head *Node = nil
	var i int64 = 0

	for i < n {
		node := &Node{
			next:  head,
			value: i,
		}
		head = node
		i++
	}

	return head
}

func main() {
	head := buildHotList(1000000)

	var count int64 = 0
	var sum int64 = 0
	for cur := head; cur != nil; cur = cur.next {
		count++
		sum += cur.value
	}

	runtime.KeepAlive(head)
	fmt.Printf("count=%d sum=%d\n", count, sum)
}
