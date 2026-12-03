// Self-check: PathfindZoneRelabel::resolve must leave the array exactly as AIPathfind.cpp's resolveZones does,
// for canonical arrays (zone labelling) and arbitrary ones (flattenZones). No engine needed:
//   g++ -std=c++17 -ICore/GameEngine/Include/GameLogic tools/tests/pathfind_zone_relabel_test.cpp -o /tmp/zr_test && /tmp/zr_test
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "PathfindZoneRelabel.h"

typedef unsigned short Zone;

// Copy of resolveZones from AIPathfind.cpp.
static void resolveZones(int srcZone, int targetZone, Zone *zoneEquivalency, int sizeOfZE)
{
	srcZone = zoneEquivalency[srcZone];
	targetZone = zoneEquivalency[targetZone];
	Zone finalZone;
	if (targetZone < srcZone)
		finalZone = zoneEquivalency[targetZone];
	else
		finalZone = zoneEquivalency[srcZone];
	for (int i = 0; i < sizeOfZE; i++)
	{
		Zone ze = zoneEquivalency[i];
		if (ze == targetZone || ze == srcZone)
			zoneEquivalency[i] = finalZone;
	}
}

int main()
{
	srand(777);
	for (int round = 0; round < 3000; ++round)
	{
		const int n = 2 + rand() % 300;
		std::vector<Zone> a(n), b(n);
		const int kind = round % 3;
		for (int i = 0; i < n; ++i)
			a[i] = (Zone)(kind == 0 ? i : rand() % n); // identity (phase 2 start) or arbitrary (flattenZones)
		if (kind == 2)
			for (int i = 0; i < n; ++i) a[i] = (Zone)(rand() % (i + 1)); // values below the index, like a flattened array
		b = a;
		PathfindZoneRelabel<Zone> rl;
		rl.build(&b[0], n, n);
		const int merges = rand() % (2 * n);
		for (int m = 0; m < merges; ++m)
		{
			const int s = rand() % n, t = rand() % n;
			resolveZones(s, t, &a[0], n);
			rl.resolve(s, t, &b[0]);
			assert(a == b);
		}
	}
	// Zone labelling: the tracked size grows as zones are created, entries above it stay identity.
	for (int round = 0; round < 1000; ++round)
	{
		const int cap = 400;
		std::vector<Zone> a(cap), b(cap);
		for (int i = 0; i < cap; ++i) a[i] = b[i] = (Zone)i;
		PathfindZoneRelabel<Zone> rl;
		rl.clear(cap);
		rl.add(&b[0], 0);
		int maxZone = 1;
		for (int step = 0; step < 600 && maxZone < cap; ++step)
		{
			if (rand() % 3 == 0)
			{
				rl.add(&b[0], maxZone);
				++maxZone;
			}
			else if (maxZone > 2)
			{
				const int s = 1 + rand() % (maxZone - 1), t = 1 + rand() % (maxZone - 1);
				resolveZones(s, t, &a[0], maxZone);
				rl.resolve(s, t, &b[0]);
				assert(a == b);
			}
		}
	}
	printf("pathfind zone relabel: identical to resolveZones\n");
	return 0;
}
