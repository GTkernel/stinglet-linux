# Linux LTS changes

Upstream changes between the LTS versions this kernel is carried on, and their
effect on the Stinglet patches. Newest first.

## 6.6 to 6.18.65

`memory.max_per_node` ports with three mechanical edits and one ordering change.

- `ac->preferred_zoneref->zone` is now `zonelist_zone(ac->preferred_zoneref)`.
- `page_counter_init()` takes a `protection_support` argument.
- `charge_memcg()` was trimmed upstream and lost its local `nr_pages`. The patch
  adds it back for the per-node charge.
- `get_page_from_freelist()`: 6.18 added a retry for busy kswapds next to the
  patch's `ZONE_MOVABLE` retry. The kswapd retry runs first. Otherwise a busy
  kswapd on the CXL node drops the `ZONE_MOVABLE` preference and fills DRAM.

Other changes:

- `cpuset_node_allowed()` is now `cpuset_current_node_allowed()`. 6.18 dropped
  the `rcu_read_lock()` pair in it (redundant under `callback_lock`), so the pair
  is dropped from the patch's split copy too.
- `mem_cgroup_migrate()` now transfers the charge. The patch has no migration
  hook, so the per-node count stays on the old node after a move.
- cgroup v1 moved to `mm/memcontrol-v1.c`. The patch has no v1 hooks.
- `memory_hugetlb_accounting`: hugetlb pages count toward a node's total but are
  not limited.
- The body of `__alloc_pages()` moved to `__alloc_frozen_pages_noprof()`. The
  patch's line there moved with it.
- Not checked: weighted interleave, `alloc_pages_nolock()`.
