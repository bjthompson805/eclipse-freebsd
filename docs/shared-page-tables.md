# Shared page tables for the dyld shared cache

Status: works, on by default (2026-12-31). With 406 macOS
processes the region's tables take 36 MB instead of 851 MB, and all of
`darwin/tests/srtest.sh` passes. The code is the
`pmap_shared_*` functions in `sys/arm64/arm64/pmap.c`;
`darwin_shared_region.c` uses them.

## Why

Every arm64e program of the Apple root maps the same shared region
(`darwin_shared_region.c`), each through page tables of its own. A minute
after macOS starts, 437 processes have 906 MB of last-level (L3) tables for
it and about 250 MB of pv entries, all wired. 95 % of the tables are in
2 MB slots that are mapped read-only and hold the same pages in every
process. One set for all is 2,038 tables, 8 MB.

xnu does the same with a "nested pmap". This is the smallest version of it
that fits FreeBSD's `sys/arm64/arm64/pmap.c`.

## The idea

- The region gets a pmap of its own, **S**. It is never active on a CPU. Its
  L3 tables map the region's read-only pages, and the pv entries of those
  mappings are S's. To the rest of the VM system S is one more process that
  maps the pages, so reclaiming a page works as it does now.
- In a process's pmap, **P**, the L2 entry of a shared slot points to S's L3
  table (a *link*), with a software bit that says so (table descriptors have
  bits 58:51 free). The link also has the hardware's read-only bit for whole
  tables (`TATTR_AP_TABLE_RO`): no program can write through one, even if an
  entry in S were wrong.
- A process that departs from the region in a slot gets its link cut and the
  slot marked *private* for good. Nothing is copied: its pages come back by
  soft faults, into a table of its own, by the code there is today.

Only slots whose mappings are all read-only in the region's template are
shared. Writable and mixed slots (43 MB in all) stay as they are.

## Rules

**R1. Only the right page gets into S.** S has the template: address range,
object, offset, protection. A fault of P's is entered into S only if the
address is in a shared slot that isn't private in P, the page belongs to the
template's object (or the object it shadows) at that very offset, the
protection is the template's, and it isn't wired. Anything else makes the
slot private in P and goes on as today. So a process's own copy of a page
can't get to the others, whatever the VM code above does.

**R2. P's functions never change a table of S's.** Each one that walks P and
may meet a link:

| Function on P | In a linked slot |
|---|---|
| `pmap_enter` | R1: enter into S and link, or make private |
| `pmap_enter_quick`, `_object` | R1, but skip the page rather than make private |
| `pmap_remove`, `pmap_map_delete` | make private |
| `pmap_protect` | nothing if the new protection allows all the template's does; else make private |
| `pmap_copy` (fork) | skip. The child isn't attached and has tables of its own until it execs: its map can differ from the parent's without a call to pmap (`minherit`). Nothing is copied into an attached pmap either (`mach_vm_copy`) |
| `pmap_unwire`, `pmap_advise` | skip (nothing in S is wired; advice is only that) |
| `pmap_extract`, `_and_hold`, `pmap_mincore`, `pmap_is_prefaultable`, `pmap_sync_icache` | read S's table, with S's lock |
| `pmap_fault`, access flag | set it with S's lock |
| `pmap_remove_pages` (exit) | sees no links, as they have no pv entries; the map's teardown then cuts them |

**R3. S's invalidations reach every process.** TLB entries made through a
link have the ASID of the process. For S, `pmap_s1_invalidate_page` and
`_strided` use the "all ASIDs" forms (`vaale1is`, `vaae1is`), and
`_all` uses `vmalle1is`. Cutting a link invalidates P's ASID only: the pages
stay mapped in S, and if one is reclaimed later, S's invalidation reaches P's
old entries too.

**R4. P's and S's locks are never held together.** With S locked,
`reclaim_pv_chunk` may lock any other pmap, and would meet P: a deadlock. So
`pmap_enter` enters into S, unlocks it, then locks P and links, unless the
slot has become private meanwhile (then today's path). Readers get the
table's address with P locked, unlock P, then lock S.

**R5. S's tables stay until S goes.** Each has one reference more than its
mappings give it, so a table whose pages were all reclaimed isn't freed under
a link. Every attached P holds a reference to S; `pmap_release` drops it, so a
P stays with the first S it gets. S's memory is never given back to other uses
(a `NOFREE` zone, as for `struct vmspace`): `pmap_remove_all` may wait for the
lock of a pmap that goes meanwhile.

**R6. S holds the objects.** `vm_object_shadow` lets a process that is an
anonymous object's only user write to it directly, without a copy. S's
reference means there is always another user.

**R7. An entry with an object of its own shares nothing.** The first write to
a copy-on-write entry, a writable memory entry of it, or a fork that shares it
(`minherit`) gives it a shadow object. Another mapping of that object can then
put a page in it without a call to this pmap. So where `vm_map.c` makes the
shadow, it calls `pmap_shared_depart`, which cuts all of the entry's slots.

## Details

- **Large pages.** S has neither 2 MB blocks nor 64 KB runs in the first
  version: promoting replaces the table that links point to, or takes entries
  out for a moment. A fault for a large page (`psind` > 0) is entered into S
  page by page. Today 4 % of the pages are in such runs.
- **Attaching** comes before the region is mapped, so that no change to the
  mappings is missed.
- **exec** can reuse a pmap. The old map's teardown has made every slot
  private by then, and `darwin_sr_exec` makes sure of it: a program that never
  maps the region must not get links. Attaching to the same S again, just
  before the region is mapped, clears the marks.
- **`struct pmap`** keeps its size, or modules built before break: two of its
  `pm_reserved` words are used, a pointer to P's side (S, and the private
  marks: 512 bytes) and flags, one of which says that a pmap is an S.
- **Resident counts** of macOS processes get smaller, as S's pages aren't
  counted in P. `top` and Activity Monitor will show less.
- **Linking everything at once** when the region is mapped, not at the first
  fault in each slot, would save most of a program's 7,800 start-up faults.
  It is a second step, once the first is proven.

## Turning it off

`vm.pmap.shared_tables`, a loader tunable, 1 by default. With 0 (in
`/boot/loader.conf.d/`) the region attaches nothing and every new branch ends
at one test of a null pointer.
`vm.pmap.shared` counts links made, links cut, pages refused (R1) and the
tables there are.

## How it could go wrong, and the test for it

Bugs here can corrupt memory without a panic, so the tests look at contents.

| Risk | Test |
|---|---|
| One process's change is seen by others | `srtest`: a program makes cache pages writable and writes, maps over them, unmaps them, takes their rights away, copies onto them (`mach_vm_copy`), forks, execs; it must see its change, and two others the old contents |
| A stale translation after a page is reclaimed | `srtest stress`: programs on all CPUs checksum cache pages while `srevict` throws the cache's pages out of memory (`msync(MS_INVALIDATE)` on its files) |
| A lost or freed table | `srtest storm`: hundreds of programs started and killed at once; then wired memory must be at its baseline when the jail stops |
| Deadlock | All of the above together |
| The module doesn't unload | `reload-darwin.sh`, after the above; `vm.pmap.shared.ntables` must be 0 |

`sh darwin/tests/srtest.sh` builds and runs these in a minute. On kernel.17,
without shared tables, all of them pass (2026-12-31). `mlock` and
`mach_vm_write` aren't tested: the Darwin layer has neither.

The first test kernel has the configuration `GENERIC-MACH-DEBUG`: its
`INVARIANTS` checks in `pmap.c` catch wrong counts early. Start it with
`debug.kassert.warn_only=1`: failed checks elsewhere are then only logged
(the first start panicked in the Wi-Fi driver, before macOS), while those in
the memory code still panic.

## Order of work

1. (written) `pmap.c`: S, links, cutting, invalidation.
2. (written) `darwin_shared_region.c`: the template, attaching at map time.
3. (written) The test programs (`darwin/tests/srtest.sh`).
4. (done, but for unloading `darwin.ko`) Test kernel with `INVARIANTS`,
   tunable on; then the tests above.
5. (done) A normal kernel, with 1 as the default. Unloading `darwin.ko` is
   still to be tested.
