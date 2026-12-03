#pragma once

// Binary min heap for the pathfinder's A* open list.
//
// The open list used to be a linked list kept sorted by inserting each cell after every cell
// whose total cost was lower or equal. Its pop order is therefore "lowest cost first, and among
// equal costs the one inserted first". Keying the heap on (cost, insertion sequence) gives exactly
// that order, so searches visit the same cells in the same order and logic stays CRC identical.
// Insert and remove are O(log n) instead of O(n).
//
// Traits supplies cost(node), seq(node) and index(node); index is the node's slot, -1 when not in the heap.
// Plain C++ so tools/tests/pathfind_open_heap_test.cpp can check it against the old list.
template <class Node, class Traits>
class PathfindOpenHeap
{
public:
	PathfindOpenHeap() : m_heap(0), m_count(0), m_capacity(0), m_seq(0), m_generation(0) {}
	~PathfindOpenHeap() { delete [] m_heap; }

	void init(int capacity) { delete [] m_heap; m_heap = new Node*[capacity]; m_capacity = capacity; m_count = 0; m_seq = 0; }

	// Forgets the nodes without touching them, like the old list's reset.
	void reset() { m_count = 0; m_seq = 0; ++m_generation; }

	bool empty() const { return m_count == 0; }
	int size() const { return m_count; }
	Node *getHead() const { return m_count ? m_heap[0] : 0; }
	Node *at(int i) const { return m_heap[i]; }

	// Changes whenever the heap is reset or a node goes into an empty heap, so at least once per search.
	unsigned int getGeneration() const { return m_generation; }

	// False only if the heap is full; the open list can never hold more cells than there are cell infos.
	bool push(Node *n)
	{
		if (m_count >= m_capacity)
			return false;
		if (m_count == 0)
			++m_generation;
		Traits::seq(n) = m_seq++;
		place(m_count, n);
		siftUp(m_count++);
		return true;
	}

	void remove(Node *n)
	{
		const int i = Traits::index(n);
		if (i < 0 || i >= m_count || m_heap[i] != n)
			return;
		Traits::index(n) = -1;
		--m_count;
		if (i == m_count)
			return;
		place(i, m_heap[m_count]);
		if (i > 0 && less(m_heap[i], m_heap[(i - 1) / 2]))
			siftUp(i);
		else
			siftDown(i);
	}

	static bool less(Node *a, Node *b)
	{
		const unsigned int ca = Traits::cost(a), cb = Traits::cost(b);
		return ca < cb || (ca == cb && Traits::seq(a) < Traits::seq(b));
	}

private:
	void place(int i, Node *n) { m_heap[i] = n; Traits::index(n) = i; }

	void siftUp(int i)
	{
		Node *n = m_heap[i];
		while (i > 0)
		{
			const int p = (i - 1) / 2;
			if (!less(n, m_heap[p]))
				break;
			place(i, m_heap[p]);
			i = p;
		}
		place(i, n);
	}

	void siftDown(int i)
	{
		Node *n = m_heap[i];
		for (;;)
		{
			int c = 2 * i + 1;
			if (c >= m_count)
				break;
			if (c + 1 < m_count && less(m_heap[c + 1], m_heap[c]))
				++c;
			if (!less(m_heap[c], n))
				break;
			place(i, m_heap[c]);
			i = c;
		}
		place(i, n);
	}

	Node **m_heap;
	int m_count;
	int m_capacity;
	unsigned int m_seq;
	unsigned int m_generation;
};
