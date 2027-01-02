package main

import (
	"fmt"
	"runtime"
	"time"
)

type Node struct {
	next  *Node
	value uint64
}

type MidNode struct {
	next *MidNode
	pad  [7]uint64 // ~64 بايت
}

type BigNode struct {
	next *BigNode
	pad  [31]uint64 // ~256 بايت
}

var (
	deadSink    *Node
	deadMidSink *MidNode
	deadBigSink *BigNode
)

func allocChain(count int, tail *Node, seed uint64) *Node {
	cur := tail
	for i := 0; i < count; i++ {
		n := &Node{
			next:  cur,
			value: seed + uint64(i),
		}
		cur = n
	}
	return cur
}

func allocDead(count int) {
	for i := 0; i < count; i++ {
		deadSink = &Node{
			next:  nil,
			value: 0xdead,
		}
	}
	deadSink = nil
}

func allocMixedDead(count int) {
	for i := 0; i < count; i++ {
		switch i % 3 {
		case 0:
			deadSink = &Node{
				next:  nil,
				value: 0xdead,
			}
		case 1:
			n := &MidNode{next: nil}
			n.pad[0] = 0xdead
			deadMidSink = n
		default:
			n := &BigNode{next: nil}
			n.pad[0] = 0xdead
			deadBigSink = n
		}
	}
	deadSink = nil
	deadMidSink = nil
	deadBigSink = nil
}

func runCycle(
	label string,
	head **Node,
	liveDur time.Duration,
	deadDur time.Duration,
	autoGC uint32,
	sumAlloc *time.Duration,
	sumPause *time.Duration,
	sumGCWall *time.Duration,
) {
	var msBefore, msAfter runtime.MemStats
	runtime.ReadMemStats(&msBefore)

	gcStart := time.Now()
	runtime.GC()
	gcWall := time.Since(gcStart)

	runtime.ReadMemStats(&msAfter)

	pauseDur := time.Duration(msAfter.PauseTotalNs - msBefore.PauseTotalNs)
	allocDur := liveDur + deadDur

	*sumAlloc += allocDur
	*sumPause += pauseDur
	*sumGCWall += gcWall

	fmt.Printf(
		"%-10s alloc=%7d us (live=%6d dead=%6d)  pause_stw=%6d us  gc_wall=%7d us  gc_auto=%2d  gc_forced=%2d  heap_live=%7d B\n",
		label,
		allocDur.Microseconds(),
		liveDur.Microseconds(),
		deadDur.Microseconds(),
		pauseDur.Microseconds(),
		gcWall.Microseconds(),
		autoGC,
		msAfter.NumGC-msBefore.NumGC,
		msAfter.HeapAlloc,
	)

	runtime.KeepAlive(*head)
}

func main() {
	// نترك GOGC وGOMAXPROCS على الإعداد الافتراضي لـ Go
	var head *Node
	var sumAlloc, sumPause, sumGCWall time.Duration

	var ms0, ms1 runtime.MemStats

	// الدورة 1: 100k حية + 400k ميتة
	runtime.ReadMemStats(&ms0)
	t0 := time.Now()
	head = allocChain(100000, head, 1)
	liveDur := time.Since(t0)
	t0 = time.Now()
	allocDead(400000)
	deadDur := time.Since(t0)
	runtime.ReadMemStats(&ms1)
	runCycle("cycle_1", &head, liveDur, deadDur, ms1.NumGC-ms0.NumGC, &sumAlloc, &sumPause, &sumGCWall)

	// الدورة 2: إضافة 300k حية + 100k ميتة
	runtime.ReadMemStats(&ms0)
	t0 = time.Now()
	head = allocChain(300000, head, 200000)
	liveDur = time.Since(t0)
	t0 = time.Now()
	allocDead(100000)
	deadDur = time.Since(t0)
	runtime.ReadMemStats(&ms1)
	runCycle("cycle_2", &head, liveDur, deadDur, ms1.NumGC-ms0.NumGC, &sumAlloc, &sumPause, &sumGCWall)

	// الدورة 3: قطع نصف السلسلة + 300k ميتة
	runtime.ReadMemStats(&ms0)
	t0 = time.Now()
	mid := head
	for i := 0; i < 200000 && mid != nil; i++ {
		mid = mid.next
	}
	if mid != nil {
		mid.next = nil
	}
	liveDur = time.Since(t0)
	t0 = time.Now()
	allocDead(300000)
	deadDur = time.Since(t0)
	runtime.ReadMemStats(&ms1)
	runCycle("cycle_3", &head, liveDur, deadDur, ms1.NumGC-ms0.NumGC, &sumAlloc, &sumPause, &sumGCWall)
	// الدورة 4: تعدد الأحجام (16B / 64B / 256B) — 300k كائن ميت مختلط
	runtime.ReadMemStats(&ms0)
	t0 = time.Now()
	allocMixedDead(300000)
	deadDur = time.Since(t0)
	liveDur = 0
	runtime.ReadMemStats(&ms1)
	runCycle("cycle_4", &head, liveDur, deadDur, ms1.NumGC-ms0.NumGC, &sumAlloc, &sumPause, &sumGCWall)
	fmt.Printf("TOTAL      alloc=%7d us  pause_stw=%6d us  gc_wall=%7d us\n",
		sumAlloc.Microseconds(),
		sumPause.Microseconds(),
		sumGCWall.Microseconds(),
	)

	runtime.KeepAlive(head)
}
