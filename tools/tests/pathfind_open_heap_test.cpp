// Self-check for the pathfinder open list heap: it must pop in exactly the order of the sorted
// linked list it replaced (insert after every cell of lower or equal cost). No engine needed:
//   g++ -std=c++17 -ICore/GameEngine/Include/GameLogic tools/tests/pathfind_open_heap_test.cpp -o /tmp/ph_test && /tmp/ph_test
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <list>
#include <vector>
#include "PathfindOpenHeap.h"

struct Node { unsigned int cost; unsigned int seq; int index; bool open; };
struct Traits
{
	static unsigned int cost(const Node *n) { return n->cost; }
	static unsigned int &seq(Node *n) { return n->seq; }
	static int &index(Node *n) { return n->index; }
};

// The old list's rule (AIPathfind.cpp forwardInsertionSort / reverseInsertionSort, both equivalent).
static void listInsert(std::list<Node *> &l, Node *n)
{
	std::list<Node *>::iterator it = l.begin();
	while (it != l.end() && (*it)->cost <= n->cost)
		++it;
	l.insert(it, n);
}

int main()
{
	srand(12345);
	for (int round = 0; round < 200; ++round)
	{
		const int nodes = 50 + rand() % 400;
		const unsigned int costRange = 1 + rand() % 40; // small ranges force many equal costs
		std::vector<Node> pool(nodes);
		for (int i = 0; i < nodes; ++i) { pool[i].index = -1; pool[i].open = false; }
		PathfindOpenHeap<Node, Traits> heap;
		heap.init(nodes);
		std::list<Node *> ref;
		for (int step = 0; step < 4000; ++step)
		{
			Node *n = &pool[rand() % nodes];
			const int op = rand() % 10;
			if (op < 5)
			{
				// open a cell, or re-open it at a new cost the way examineNeighboringCells does (remove, set cost, insert)
				if (n->open) { heap.remove(n); ref.remove(n); }
				n->cost = rand() % costRange;
				assert(heap.push(n));
				listInsert(ref, n);
				n->open = true;
			}
			else if (op < 8 && !ref.empty())
			{
				Node *h = heap.getHead();
				assert(h == ref.front());
				heap.remove(h);
				ref.pop_front();
				h->open = false;
			}
			else if (n->open)
			{
				heap.remove(n);
				ref.remove(n);
				n->open = false;
				assert(n->index == -1);
			}
			assert(heap.size() == (int)ref.size());
			assert(heap.getHead() == (ref.empty() ? nullptr : ref.front()));
		}
		while (!ref.empty())
		{
			assert(heap.getHead() == ref.front());
			heap.remove(heap.getHead());
			ref.pop_front();
		}
		assert(heap.empty());
	}
	printf("pathfind open heap: pop order matches the sorted list\n");
	return 0;
}
