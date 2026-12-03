#pragma once

// Fast exact replacement for the pathfinder's resolveZones() during a zone rebuild.
//
// resolveZones(src, tgt, eq, size) reads s = eq[src] and t = eq[tgt], picks f = eq[min(s, t)], then scans
// every index below size and sets eq[i] = f wherever eq[i] was s or t. A full map rebuild does thousands of
// these, each scanning thousands of entries. This keeps, for every value, the list of indices that hold it,
// so a merge only rewrites the indices whose value changes. It writes exactly the same values to exactly the
// same entries as the scan, for any array contents, so zone numbers and equivalences stay identical.
// tools/tests/pathfind_zone_relabel_test.cpp checks it against the original.
//
// Use: build() over the array (or start empty and add() each index as it comes into use), then resolve()
// instead of resolveZones(). Only indices that were built or added take part, which matches resolveZones'
// size bound when exactly the indices below that size are tracked.
template <class Value>
class PathfindZoneRelabel
{
public:
	PathfindZoneRelabel() : m_head(0), m_tail(0), m_next(0), m_capacity(0) {}
	~PathfindZoneRelabel() { release(); }

	// Track no index yet; values and indices must stay below capacity.
	void clear(int capacity)
	{
		if (capacity > m_capacity)
		{
			release();
			m_head = new int[capacity];
			m_tail = new int[capacity];
			m_next = new int[capacity];
			m_capacity = capacity;
		}
		for (int v = 0; v < capacity; ++v)
			m_head[v] = -1;
	}

	// Track index i, which currently holds value eq[i].
	void add(const Value *eq, int i)
	{
		const int v = eq[i];
		m_next[i] = -1;
		if (m_head[v] < 0)
			m_head[v] = i;
		else
			m_next[m_tail[v]] = i;
		m_tail[v] = i;
	}

	// Track indices 0..size-1.
	void build(const Value *eq, int size, int capacity)
	{
		clear(capacity);
		for (int i = 0; i < size; ++i)
			add(eq, i);
	}

	void resolve(int srcZone, int targetZone, Value *eq)
	{
		const int s = eq[srcZone];
		const int t = eq[targetZone];
		const int f = (t < s) ? eq[t] : eq[s];
		moveAll(s, f, eq);
		if (t != s)
			moveAll(t, f, eq);
	}

private:
	void moveAll(int from, int to, Value *eq)
	{
		if (from == to || m_head[from] < 0)
			return;
		for (int i = m_head[from]; i >= 0; i = m_next[i])
			eq[i] = (Value)to;
		if (m_head[to] < 0)
			m_head[to] = m_head[from];
		else
			m_next[m_tail[to]] = m_head[from];
		m_tail[to] = m_tail[from];
		m_head[from] = -1;
	}

	void release()
	{
		delete [] m_head;
		delete [] m_tail;
		delete [] m_next;
		m_head = m_tail = m_next = 0;
		m_capacity = 0;
	}

	int *m_head;
	int *m_tail;
	int *m_next;
	int m_capacity;
};
