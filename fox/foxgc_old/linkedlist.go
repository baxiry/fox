package main

import "fmt"

type Node struct {
	next  *Node
	value int64
	tag   int64
}

func makeNode(value, tag int64, next *Node) *Node {
	return &Node{
		next:  next,
		value: value,
		tag:   tag,
	}
}

func insertFront(head *Node, val, tag int64) *Node {
	return makeNode(val, tag, head)
}

func insertAt(head *Node, index, val, tag int64) *Node {
	if head == nil || index <= 0 {
		return insertFront(head, val, tag)
	}
	cur := head
	for i := int64(0); i < index-1 && cur.next != nil; i++ {
		cur = cur.next
	}
	cur.next = makeNode(val, tag, cur.next)
	return head
}

func deleteOneKeepThree(headRef **Node, removedCount *int64, liveLen *int64) {
	if *headRef == nil {
		return
	}

	cur := *headRef
	*headRef = cur.next
	*removedCount++
	if *liveLen > 0 {
		*liveLen--
	}

	var prev *Node
	cur = *headRef

	for cur != nil {
		for k := 0; k < 3 && cur != nil; k++ {
			prev = cur
			cur = cur.next
		}

		if cur != nil {
			nextNode := cur.next
			if prev != nil {
				prev.next = nextNode
			} else {
				*headRef = nextNode
			}
			*removedCount++
			if *liveLen > 0 {
				*liveLen--
			}
			cur = nextNode
		}
	}
}

func main() {
	const iterations int64 = 600000
	const maxLiveLen int64 = 4096

	var head *Node
	var liveLen int64
	var removedCount int64

	for i := int64(0); i < iterations; i++ {
		head = insertFront(head, i, 1+(i&0xff))
		liveLen++

		if (i%3) == 0 && liveLen > 1 {
			mid := i % liveLen
			head = insertAt(head, mid, i*10, 2+((i>>2)&0xff))
			liveLen++
		}

		_ = makeNode(i^0x55AA, 9, nil)

		if liveLen > maxLiveLen {
			deleteOneKeepThree(&head, &removedCount, &liveLen)
		}
	}

	var count int64
	var sum int64
	for cur := head; cur != nil; cur = cur.next {
		count++
		sum += cur.value + cur.tag
	}

	fmt.Printf("count=%d removed=%d sum=%d\n", count, removedCount, sum)
}
