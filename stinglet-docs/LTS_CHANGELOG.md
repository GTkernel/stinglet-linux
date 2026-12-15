# Linux LTS changes

What changed in Linux between the LTS versions we carry this kernel on, and how
it affects our changes. Newest first.

## 6.6 to 6.18.65

`memory.max_per_node` ports with three mechanical edits and one ordering change.

- `ac->preferred_zoneref->zone` is now `zonelist_zone(ac->preferred_zoneref)`.
- `page_counter_init()` takes a `protection_support` argument.
- `charge_memcg()` was rewritten upstream; the per-node charge was reapplied by hand.
- `get_page_from_freelist()`: 6.18 added a retry for busy kswapds next to our
  `ZONE_MOVABLE` retry. The kswapd retry runs first. Otherwise a busy kswapd on
  the CXL node makes us drop the `ZONE_MOVABLE` preference and fill DRAM.

Other changes:

- `cpuset_node_allowed()` is now `cpuset_current_node_allowed()`. 6.18 dropped
  the `rcu_read_lock()` pair in it; our split copy still has it (harmless).
- `mem_cgroup_migrate()` now transfers the charge. We have no migration hook, so
  the per-node count stays on the old node after a move.
- cgroup v1 moved to `mm/memcontrol-v1.c`. We have no v1 hooks.
- `memory_hugetlb_accounting`: hugetlb pages count toward a node's total but are
  not limited.
- `__alloc_pages()` is now `__alloc_frozen_pages_noprof()`. Rename only.
- Not checked: weighted interleave, `alloc_pages_nolock()`.
