// PEP 848 collectors adapted from ms-incremental-gc.

#include "Python.h"
#include "pycore_gc_plugin.h"

#define _PyGC_DEFAULT_NURSERY_THRESHOLD 2000
#define _PyGC_NURSERY_SIZE_UNIT 1024
#define MAX_AGING_SPACES (1 << 16)

#define GC_NEXT _PyGCHead_NEXT
#define GC_PREV _PyGCHead_PREV
#define AS_GC _Py_AS_GC
#define FROM_GC _Py_FROM_GC
#define NEXT_MASK _PyGC_NEXT_FLAGS
#define NEXT_MASK_OLD_SPACE _PyGC_NEXT_COLLECTOR

enum gc_implementation {
    GC_IMPL_LEGACY,
    GC_IMPL_INCREMENTAL,
};

typedef struct {
    const PyGCHostAPI *host;
    enum gc_implementation implementation;
    struct {
        PyGC_Head *nursery;
        PyGC_Head *aging;
        Py_ssize_t available_memory;
        int threshold;
        int aging_threshold;
        int aging_spaces;
        int next;
    } young;
    struct gc_generation old[3];
    Py_ssize_t long_lived_pending;
    Py_ssize_t long_lived_total;
    Py_ssize_t old_work;
    int visited_space;
    int next_gen;
    bool collecting;
} GCState;

static inline bool
gc_list_is_empty(PyGC_Head *head)
{
    return GC_NEXT(head) == head;
}

/* prepend list `from` onto list `to`; `from` becomes an empty list */
static void
gc_list_merge_front(PyGC_Head *from, PyGC_Head *to)
{
    assert(from != to);
    if (!gc_list_is_empty(from)) {
        PyGC_Head *to_head = GC_NEXT(to);
        PyGC_Head *from_head = GC_NEXT(from);
        PyGC_Head *from_tail = GC_PREV(from);
        assert(from_head != from);
        assert(from_tail != from);

        _PyGCHead_SET_PREV(to_head, from_tail);
        _PyGCHead_SET_NEXT(from_tail, to_head);

        _PyGCHead_SET_PREV(from_head, to);
        _PyGCHead_SET_NEXT(to, from_head);
    }
    from->_gc_next = (uintptr_t)from;
    from->_gc_prev = (uintptr_t)from;
}

static inline int
gc_old_space(PyGC_Head *gc)
{
    return (gc->_gc_next & NEXT_MASK_OLD_SPACE) != 0;
}

static inline void
gc_flip_old_space_object(PyGC_Head *gc)
{
    gc->_gc_next ^= NEXT_MASK_OLD_SPACE;
}

/* A physical old-generation space has one tag value for all its objects.
   Flip the whole space only when it is moved to a space with the other tag. */
static void
gc_flip_old_space(PyGC_Head *space)
{
    for (PyGC_Head *gc = GC_NEXT(space); gc != space; gc = GC_NEXT(gc)) {
        gc_flip_old_space_object(gc);
    }
}

struct incremental_region {
    PyGC_Head *region;
    Py_ssize_t size;
    uintptr_t pending_tag;
    const PyGCHostAPI *host;
};

static int
visit_pending_object(PyObject *op, void *arg)
{
    struct incremental_region *region = arg;
    if (_PyObject_IS_GC(op) && _PyObject_GC_IS_TRACKED(op)) {
        PyGC_Head *gc = AS_GC(op);
        /* This also excludes frozen objects, whose unreachable bit makes
           their tag different from both normal old-space tags. */
        if ((gc->_gc_next & NEXT_MASK) == region->pending_tag) {
            gc_flip_old_space_object(gc);
            region->host->list_move(gc, region->region);
            region->size++;
        }
    }
    return 0;
}

static Py_ssize_t
expand_incremental_region(GCState *gcstate, PyGC_Head *region,
                          PyGC_Head *first)
{
    struct incremental_region state = {
        .region = region,
        .host = gcstate->host,
        .pending_tag = gcstate->visited_space ? 0 : NEXT_MASK_OLD_SPACE,
    };
    for (PyGC_Head *gc = first; gc != region; gc = GC_NEXT(gc)) {
        PyObject *op = FROM_GC(gc);
        traverseproc traverse = Py_TYPE(op)->tp_traverse;
        (void)traverse(op, visit_pending_object, &state);
    }
    return state.size;
}

/* Move sys from pending to the reachable worklist at the start of an
   old-generation pass.  Like visited objects, reachable objects carry the
   current visited-space tag. */
static void
seed_reachable_space(GCState *gcstate, PyThreadState *tstate)
{
    PyGC_Head *reachable = &gcstate->old[2].head;
    assert(gc_list_is_empty(reachable));

    PyObject *sys = tstate->interp->sysdict;
    if (sys == NULL) {
        return;
    }

    struct incremental_region state = {
        .region = reachable,
        .host = gcstate->host,
        .pending_tag = gcstate->visited_space ? 0 : NEXT_MASK_OLD_SPACE,
    };
    (void)visit_pending_object(sys, &state);
}

static void
flip_incremental_old_spaces(GCState *gcstate, PyThreadState *tstate)
{
    /* The reachable tag follows visited_space, so the worklist must be empty
       while the meaning of that tag changes. */
    assert(gc_list_is_empty(&gcstate->old[2].head));
    gcstate->visited_space ^= 1;
    seed_reachable_space(gcstate, tstate);
}

/* Move the transitive closure of the reachable worklist to visited without
   considering it as a collection candidate. */
static Py_ssize_t
scan_reachable_space(GCState *gcstate, PyGC_Head *visited)
{
    PyGC_Head *reachable = &gcstate->old[2].head;
    struct incremental_region state = {
        .region = reachable,
        .host = gcstate->host,
        .pending_tag = gcstate->visited_space ? 0 : NEXT_MASK_OLD_SPACE,
    };
    Py_ssize_t moved_to_visited = 0;

    while (!gc_list_is_empty(reachable)) {
        PyGC_Head *gc = GC_NEXT(reachable);
        assert(gc_old_space(gc) == gcstate->visited_space);
        gcstate->host->list_move(gc, visited);
        moved_to_visited++;

        PyObject *op = FROM_GC(gc);
        traverseproc traverse = Py_TYPE(op)->tp_traverse;
        (void)traverse(op, visit_pending_object, &state);
        if (moved_to_visited >= gcstate->old_work) {
            return moved_to_visited;
        }
    }
    return moved_to_visited;
}

static void
validate_old_space(GCState *gcstate)
{
#ifndef NDEBUG
    for (int i = 0; i < 3; i++) {
        int tag = i == 2 ? gcstate->visited_space : i;
        PyGC_Head *head = &gcstate->old[i].head;
        for (PyGC_Head *gc = GC_NEXT(head); gc != head; gc = GC_NEXT(gc)) {
            assert(gc_old_space(gc) == tag);
        }
    }
#endif
}

static int
gc_select_generation(GCState *gcstate)
{
    if (gcstate->young.available_memory > 0) {
        return -1;
    }

    if (gcstate->implementation == GC_IMPL_LEGACY) {
        int counts[2] = {
            gcstate->old[0].count,
            gcstate->old[1].count,
        };
        int thresholds[2] = {
            gcstate->old[0].threshold,
            gcstate->old[1].threshold,
        };
        for (int i = 1; i >= 0; i--) {
            if (counts[i] <= thresholds[i]) {
                continue;
            }
            /* Avoid quadratic performance degradation in number
               of tracked objects (see also issue #4074):

               To limit the cost of garbage collection, there are two strategies;
                 - make each collection faster, e.g. by scanning fewer objects
                 - do less collections
               This heuristic is about the latter strategy.

               In addition to the various configurable thresholds, we only trigger a
               full collection if the ratio

                long_lived_pending / long_lived_total

               is above a given value (hardwired to 25%).

               The reason is that, while "non-full" collections (i.e., collections of
               the young and middle generations) will always examine roughly the same
               number of objects -- determined by the aforementioned thresholds --,
               the cost of a full collection is proportional to the total number of
               long-lived objects, which is virtually unbounded.

               Indeed, it has been remarked that doing a full collection every
               <constant number> of object creations entails a dramatic performance
               degradation in workloads which consist in creating and storing lots of
               long-lived objects (e.g. building a large list of GC-tracked objects would
               show quadratic performance, instead of linear as expected: see issue #4074).

               Using the above ratio, instead, yields amortized linear performance in
               the total number of objects (the effect of which can be summarized
               thusly: "each full garbage collection is more and more costly as the
               number of objects grows, but we do fewer and fewer of them").

               This heuristic was suggested by Martin von Löwis on python-dev in
               June 2008. His original analysis and proposal can be found at:
               http://mail.python.org/pipermail/python-dev/2008-June/080579.html
            */
            if (i == 1 &&
                gcstate->long_lived_pending < gcstate->long_lived_total / 4)
            {
                continue;
            }
            return i + 1;
        }
        return 0;
    }

    int gen = gcstate->next_gen;
    gcstate->next_gen = gen ^ 1;
    return gen;
}

static inline void
validate_list(PyGC_Head *head, bool collecting)
{
#ifndef NDEBUG
    assert((head->_gc_next & NEXT_MASK) == 0);
    PyGC_Head *prev = head;
    for (PyGC_Head *gc = GC_NEXT(head); gc != head; gc = GC_NEXT(gc)) {
        assert(gc != NULL);
        assert(GC_PREV(gc) == prev);
        assert((gc->_gc_next & _PyGC_NEXT_UNREACHABLE) == 0);
        assert(((gc->_gc_prev & _PyGC_PREV_MASK_COLLECTING) != 0) == collecting);
        prev = gc;
    }
    assert(GC_PREV(head) == prev);
#endif
}

/* Reclaim cycles in a region and move survivors to its destination. */
static Py_ssize_t
gc_collect_region(const PyGCHostAPI *host, PyThreadState *tstate,
                  PyGC_Head *young, PyGC_Head *old,
                  struct gc_generation_stats *stats, uintptr_t survivor_tag)
{
    struct _gc_runtime_state *gcstate = &tstate->interp->gc;
    PyGC_Head unreachable, finalizers;
    assert((survivor_tag & ~NEXT_MASK_OLD_SPACE) == 0);
    validate_list(old, false);

    Py_ssize_t reachable;
    stats->candidates += host->deduce_unreachable(young, &unreachable, &reachable);
    if (young != old) {
        host->list_merge(young, old);
    }

    /* All objects in unreachable are trash, but objects reachable from
     * legacy finalizers (e.g. tp_del) can't safely be deleted.
     */
    host->list_init(&finalizers);
    // move_legacy_finalizers() clears the unreachable flag on each node.
    host->move_legacy_finalizers(&unreachable, &finalizers);
    /* finalizers contains the unreachable objects with a legacy finalizer;
     * unreachable objects reachable *from* those are also uncollectable,
     * and we move those into the finalizers list too.
     */
    host->move_legacy_finalizer_reachable(&finalizers);

    validate_list(&finalizers, false);
    validate_list(&unreachable, true);

    bool needs_resurrection_check = false;

    /* Print debugging information. */
    if (gcstate->debug & _PyGC_DEBUG_COLLECTABLE) {
        /* sys.stderr.write() can resurrect objects. */
        needs_resurrection_check = true;
        host->debug_cycles("collectable", &unreachable);
    }

    /* Clear weakrefs and invoke callbacks as necessary. */
    stats->collected += host->handle_weakref_callbacks(
        &unreachable, old, survivor_tag, &needs_resurrection_check);
    validate_list(old, false);
    validate_list(&unreachable, true);

    /* Call tp_finalize on objects which have one. */
    host->finalize_garbage(tstate, &unreachable, &needs_resurrection_check);

    /* Handle any objects that may have resurrected after the call
     * to 'finalize_garbage' and continue the collection with the
     * objects that are still unreachable */
    PyGC_Head final_unreachable;
    if (needs_resurrection_check) {
        host->handle_resurrected_objects(&unreachable, &final_unreachable, old);
    }
    else {
        /* No Python code ran during finalization, so the original
         * unreachable set is still valid. */
        host->list_init(&final_unreachable);
        host->list_merge(&unreachable, &final_unreachable);
    }

    /* Clear weakrefs to objects in the unreachable set.  No Python-level
     * code must be allowed to access those unreachable objects.  During
     * delete_garbage(), finalizers outside the unreachable set might run
     * and create new weakrefs.  If those weakrefs were not cleared, they
     * could reveal unreachable objects.  Callbacks are not executed.
     */
    host->clear_weakrefs(&final_unreachable);

    /* Call tp_clear on objects in the final_unreachable set.  This will cause
    * the reference cycles to be broken.  It may also cause some objects
    * in finalizers to be freed.
    */
    stats->collected += host->list_size(&final_unreachable);
    host->delete_garbage(tstate, gcstate, &final_unreachable, old);

    /* Collect statistics on uncollectable objects found and print
     * debugging information. */
    if (gcstate->debug & _PyGC_DEBUG_UNCOLLECTABLE) {
        stats->uncollectable += host->debug_cycles("uncollectable", &finalizers);
    }
    else {
        stats->uncollectable += host->list_size(&finalizers);
    }
    host->handle_legacy_finalizers(tstate, gcstate, &finalizers, old);
    validate_list(old, false);
    return reachable;
}

static void
gc_collect_legacy_generation0(GCState *gcstate, PyThreadState *tstate,
                              struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;
    gcstate->old[0].count++;
    host->untrack_tuples(gcstate->young.nursery);
    gc_collect_region(host, tstate, gcstate->young.nursery,
                      &gcstate->young.aging[0], stats, 0);
}

static void
gc_collect_legacy_generation1(GCState *gcstate, PyThreadState *tstate,
                              struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;
    gcstate->old[0].count = 0;
    gcstate->old[1].count++;
    host->list_merge(gcstate->young.nursery, &gcstate->young.aging[0]);
    host->untrack_tuples(&gcstate->young.aging[0]);
    gcstate->long_lived_pending += gc_collect_region(
        host, tstate, &gcstate->young.aging[0], &gcstate->old[0].head, stats, 0);
}

static void
gc_collect_legacy_generation2(GCState *gcstate, PyThreadState *tstate,
                              struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;
    gcstate->old[0].count = 0;
    gcstate->old[1].count = 0;
    host->list_merge(gcstate->young.nursery, &gcstate->old[0].head);
    host->list_merge(&gcstate->young.aging[0], &gcstate->old[0].head);
    host->untrack_tuples(&gcstate->old[0].head);
    gcstate->long_lived_total = gc_collect_region(
        host, tstate, &gcstate->old[0].head, &gcstate->old[0].head, stats, 0);
    gcstate->long_lived_pending = 0;
    host->clear_freelists(tstate->interp);
}

/* Scavenge the oldest aging space and rotate the nursery into it. */
static void
gc_collect_incremental_young(GCState *gcstate, PyThreadState *tstate,
                             struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    PyGC_Head *old = &gcstate->old[gcstate->visited_space].head;
    PyGC_Head *collecting;

    PyGC_Head survivors;
    host->list_init(&survivors);

    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;

    collecting = &gcstate->young.aging[gcstate->young.next];
    gcstate->young.next++;
    if (gcstate->young.next == gcstate->young.aging_spaces) {
        gcstate->young.next = 0;
    }
    host->untrack_tuples(collecting);
    /* Young objects start with the old[0] tag. */
    if (gcstate->visited_space == 1) {
        gc_flip_old_space(collecting);
    }
    uintptr_t tag = gcstate->visited_space ? NEXT_MASK_OLD_SPACE : 0;
    gcstate->old_work += gc_collect_region(
        host, tstate, collecting, &survivors, stats, tag);
    validate_old_space(gcstate);
    gc_list_merge_front(&survivors, old);
    validate_old_space(gcstate);

    host->list_merge(gcstate->young.nursery, collecting);
    validate_old_space(gcstate);
}

/* Collect the entire heap. */
static void
gc_collect_incremental_full(GCState *gcstate, PyThreadState *tstate,
                            struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;

    /* Reachable objects have the visited tag.  Normalize it before merging
       the reachable worklist into old[0]. */
    if (gcstate->visited_space == 1) {
        gc_flip_old_space(&gcstate->old[2].head);
    }
    host->list_merge(&gcstate->old[2].head, &gcstate->old[0].head);

    /* old[1] is being merged into old[0], so its tag must flip. */
    gc_flip_old_space(&gcstate->old[1].head);
    host->list_merge(&gcstate->old[1].head, &gcstate->old[0].head);
    gcstate->visited_space = 0;
    host->list_merge(gcstate->young.nursery, &gcstate->old[0].head);
    for (int i = 0; i < gcstate->young.aging_spaces; i++) {
        host->list_merge(&gcstate->young.aging[i], &gcstate->old[0].head);
    }
    gcstate->young.next = 0;
    gcstate->old[1].count = 0;
    host->untrack_tuples(&gcstate->old[0].head);
    // All objects are now in old[0]
    // Make old[0] the pending space, move all reachable objects, then collect.
    gcstate->visited_space = 1;
    validate_old_space(gcstate);
    seed_reachable_space(gcstate, tstate);
    gcstate->old_work = INTPTR_MAX;
    scan_reachable_space(gcstate, &gcstate->old[1].head);
    validate_old_space(gcstate);
    gc_flip_old_space(&gcstate->old[0].head);
    gc_collect_region(host, tstate, &gcstate->old[0].head, &gcstate->old[1].head,
                      stats, NEXT_MASK_OLD_SPACE);
    validate_old_space(gcstate);
    gcstate->old_work = 0;
    host->clear_freelists(tstate->interp);
}

/* Collect one old-generation increment. */
static void
gc_collect_incremental_old(GCState *gcstate, PyThreadState *tstate,
                           struct gc_generation_stats *stats)
{
    const PyGCHostAPI *host = gcstate->host;
    gcstate->young.available_memory =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;
    if (gcstate->old_work <= 0) {
        return;
    }
    gcstate->old[1].count++;
    PyGC_Head *reachable = &gcstate->old[2].head;
    PyGC_Head *pending = &gcstate->old[gcstate->visited_space ^ 1].head;
    if (gc_list_is_empty(pending) && gc_list_is_empty(reachable)) {
        flip_incremental_old_spaces(gcstate, tstate);
        pending = &gcstate->old[gcstate->visited_space ^ 1].head;
    }
    PyGC_Head *visited = &gcstate->old[gcstate->visited_space].head;
    Py_ssize_t increment_size = 0;
    PyGC_Head increment;
    host->list_init(&increment);
    PyGC_Head survivors;
    host->list_init(&survivors);
    while (increment_size < gcstate->old_work &&
           (!gc_list_is_empty(reachable) || !gc_list_is_empty(pending)))
    {
        if (!gc_list_is_empty(reachable)) {
            increment_size += scan_reachable_space(gcstate, visited);
            continue;
        }
        assert(gc_list_is_empty(&increment));
        assert(gc_list_is_empty(&survivors));
        PyGC_Head *first = GC_PREV(pending);
        gc_flip_old_space_object(first);
        host->list_move(first, &increment);
        increment_size++;
        increment_size += expand_incremental_region(
            gcstate, &increment, first);
        uintptr_t tag = gcstate->visited_space ? NEXT_MASK_OLD_SPACE : 0;
        gc_collect_region(host, tstate, &increment, &survivors, stats, tag);
        gc_list_merge_front(&survivors, visited);
    }
    if (increment_size > 0) {
        gcstate->old_work -= increment_size;
        gcstate->old_work += stats->collected * 2;
    }
    if (gc_list_is_empty(pending) && gc_list_is_empty(reachable)) {
        flip_incremental_old_spaces(gcstate, tstate);
        gcstate->old_work = 0;
        host->clear_freelists(tstate->interp);
    }
}

static void
gc_collect_generation(GCState *gcstate, PyThreadState *tstate, int generation,
                      struct gc_generation_stats *stats)
{
    if (gcstate->implementation == GC_IMPL_LEGACY) {
        switch (generation) {
            case 0:
                gc_collect_legacy_generation0(gcstate, tstate, stats);
                break;
            case 1:
                gc_collect_legacy_generation1(gcstate, tstate, stats);
                break;
            default:
                gc_collect_legacy_generation2(gcstate, tstate, stats);
                break;
        }
    }
    else {
        switch (generation) {
            case 0:
                gc_collect_incremental_young(gcstate, tstate, stats);
                break;
            case 1:
                gc_collect_incremental_old(gcstate, tstate, stats);
                break;
            default:
                gc_collect_incremental_full(gcstate, tstate, stats);
                break;
        }
    }
}

static int
gc_aging_spaces(int threshold)
{
    return threshold / 2 + threshold % 2;
}

static int
gc_resize_aging_space(GCState *gcstate, int threshold)
{
    int spaces = gc_aging_spaces(threshold);
    if (spaces > MAX_AGING_SPACES) {
        PyErr_Format(PyExc_ValueError,
                     "threshold1 creates too many GC aging spaces (maximum %d)",
                     MAX_AGING_SPACES);
        return -1;
    }
    if (gcstate->collecting || gcstate->young.aging_spaces == spaces) {
        gcstate->young.aging_threshold = threshold;
        return 0;
    }

    PyGC_Head *aging = PyMem_RawCalloc(spaces, sizeof(*aging));
    if (aging == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (int i = 0; i < spaces; i++) {
        gcstate->host->list_init(&aging[i]);
    }
    for (int i = 0; i < gcstate->young.aging_spaces; i++) {
        int index = (gcstate->young.next + i) % gcstate->young.aging_spaces;
        gcstate->host->list_merge(&gcstate->young.aging[index], &aging[0]);
    }
    PyMem_RawFree(gcstate->young.aging);
    gcstate->young.aging = aging;
    gcstate->young.aging_spaces = spaces;
    gcstate->young.aging_threshold = threshold;
    gcstate->young.next = 0;
    return 0;
}

static int
gc_init(PyInterpreterState *interp, const PyGCHostAPI *host, void **context,
        enum gc_implementation implementation)
{
    if (host->struct_size < sizeof(*host)) {
        return -1;
    }
    GCState *gcstate = PyMem_RawCalloc(1, sizeof(*gcstate));
    if (gcstate == NULL) {
        return -1;
    }
    gcstate->host = host;
    gcstate->implementation = implementation;
    gcstate->young.nursery = interp->gc.generation0;
    gcstate->young.threshold = _PyGC_DEFAULT_NURSERY_THRESHOLD;
    gcstate->young.available_memory =
        _PyGC_DEFAULT_NURSERY_THRESHOLD * _PyGC_NURSERY_SIZE_UNIT;
    gcstate->old[0].threshold = 10;
    gcstate->old[1].threshold = 10;
    for (int i = 0; i < 3; i++) {
        host->list_init(&gcstate->old[i].head);
    }
    int threshold = implementation == GC_IMPL_LEGACY ? 1 : 10;
    int spaces = gc_aging_spaces(threshold);
    gcstate->young.aging = PyMem_RawCalloc(spaces, sizeof(PyGC_Head));
    if (gcstate->young.aging == NULL) {
        PyMem_RawFree(gcstate);
        return -1;
    }
    for (int i = 0; i < spaces; i++) {
        host->list_init(&gcstate->young.aging[i]);
    }
    gcstate->young.aging_threshold = threshold;
    gcstate->young.aging_spaces = spaces;
    *context = gcstate;
    return 0;
}

static int
gc_init_legacy(PyInterpreterState *interp, const PyGCHostAPI *host, void **context)
{
    return gc_init(interp, host, context, GC_IMPL_LEGACY);
}

static int
gc_init_incremental(PyInterpreterState *interp, const PyGCHostAPI *host,
                    void **context)
{
    return gc_init(interp, host, context, GC_IMPL_INCREMENTAL);
}

static void
gc_record_allocation(PyThreadState *tstate, size_t size)
{
    GCState *gcstate = tstate->interp->gc.plugin_ctx;
    Py_ssize_t available = gcstate->young.available_memory;
    if (available > 0 && size <= (size_t)available) {
        gcstate->young.available_memory = available - (Py_ssize_t)size;
        return;
    }
    gcstate->young.available_memory = 0;
    if (gcstate->young.threshold != 0) {
        gcstate->host->schedule(tstate);
    }
}

static Py_ssize_t
gc_collect_main(PyThreadState *tstate, int generation, _PyGC_Reason reason)
{
    GCState *gcstate = tstate->interp->gc.plugin_ctx;
    if (generation == _PyGC_GENERATION_AUTO) {
        generation = gc_select_generation(gcstate);
        if (generation < 0) {
            return 0;
        }
    }

    gcstate->collecting = true;
    const PyGCHostAPI *host = gcstate->host;
    struct gc_generation_stats stats = {0};
    host->collect_start(tstate, generation, reason, &stats);
    gc_collect_generation(gcstate, tstate, generation, &stats);
    host->collect_stop(tstate->interp, &stats);
    host->collect_done(tstate, generation, reason, &stats);
    gcstate->collecting = false;
    if (gcstate->implementation == GC_IMPL_INCREMENTAL) {
        int threshold = gcstate->young.aging_threshold;
        if (gcstate->young.aging_spaces != gc_aging_spaces(threshold) &&
            gc_resize_aging_space(gcstate, threshold) < 0) {
            PyErr_FormatUnraisable("Exception ignored while resizing GC aging spaces");
        }
        validate_old_space(gcstate);
    }
    return stats.collected + stats.uncollectable;
}

static void
gc_fini(void *context)
{
    GCState *gcstate = context;
    for (int i = 0; i < gcstate->young.aging_spaces; i++) {
        gcstate->host->list_merge(&gcstate->young.aging[i], gcstate->young.nursery);
    }
    for (int i = 0; i < 3; i++) {
        gcstate->host->list_merge(&gcstate->old[i].head, gcstate->young.nursery);
    }
    PyMem_RawFree(gcstate->young.aging);
    PyMem_RawFree(gcstate);
}

static int
gc_visit_spaces(PyInterpreterState *interp, PyGCVisitSpace visit, void *arg)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    int result = visit(gcstate->young.nursery, 0, arg);
    for (int i = 0; result == 0 && i < gcstate->young.aging_spaces; i++) {
        result = visit(&gcstate->young.aging[i],
                       gcstate->implementation == GC_IMPL_LEGACY ? 1 : 0, arg);
    }
    for (int i = 0; result == 0 && i < 3; i++) {
        result = visit(&gcstate->old[i].head, 2, arg);
    }
    return result;
}

static void
gc_did_freeze(PyInterpreterState *interp)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    gcstate->young.next = 0;
    gcstate->old[0].count = 0;
    gcstate->old[1].count = 0;
    gcstate->old_work = 0;
}

static PyGC_Head *
gc_unfreeze_destination(PyInterpreterState *interp, uintptr_t *tag)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    if (gcstate->implementation == GC_IMPL_LEGACY) {
        return &gcstate->old[0].head;
    }
    *tag = gcstate->visited_space ? NEXT_MASK_OLD_SPACE : 0;
    return &gcstate->old[gcstate->visited_space].head;
}

static int
gc_set_threshold(PyInterpreterState *interp, const int *thresholds,
                 unsigned int mask)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    if (gcstate->implementation == GC_IMPL_LEGACY) {
        if (mask & 2) {
            gcstate->old[0].threshold = thresholds[1];
        }
        if (mask & 4) {
            gcstate->old[1].threshold = thresholds[2];
        }
    }
    else {
        if ((mask & 2) &&
            gc_resize_aging_space(gcstate, Py_MAX(thresholds[1], 1)) < 0)
        {
            return -1;
        }
        if (mask & 4) {
            gcstate->old[0].threshold = thresholds[2];
            gcstate->old[1].threshold = thresholds[2];
        }
    }
    gcstate->young.threshold = thresholds[0];
    gcstate->young.available_memory =
        (Py_ssize_t)thresholds[0] * _PyGC_NURSERY_SIZE_UNIT;
    return 0;
}

static void
gc_get_threshold(PyInterpreterState *interp, int *thresholds)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    thresholds[0] = gcstate->young.threshold;
    if (gcstate->implementation == GC_IMPL_LEGACY) {
        thresholds[1] = gcstate->old[0].threshold;
        thresholds[2] = gcstate->old[1].threshold;
    }
    else {
        thresholds[1] = gcstate->young.aging_threshold;
        thresholds[2] = gcstate->old[0].threshold;
    }
}

static void
gc_get_count(PyInterpreterState *interp, Py_ssize_t *counts)
{
    GCState *gcstate = interp->gc.plugin_ctx;
    Py_ssize_t capacity =
        (Py_ssize_t)gcstate->young.threshold * _PyGC_NURSERY_SIZE_UNIT;
    counts[0] = (capacity - gcstate->young.available_memory) /
                _PyGC_NURSERY_SIZE_UNIT;
    counts[1] = gcstate->implementation == GC_IMPL_LEGACY
        ? gcstate->old[0].count : gcstate->next_gen;
    counts[2] = gcstate->old[1].count;
}

static const PyGCSpec legacy = {
    .struct_size = sizeof(PyGCSpec),
    .spec_abi_version = PyGC_SPEC_ABI_VERSION,
    .abi_flags = PyGC_ABI_GIL,
    .gc_abi_tag = PyGC_ABI_TAG,
    .name = "legacy",
    .init = gc_init_legacy,
    .fini = gc_fini,
    .methods = {
        .allocated = gc_record_allocation,
        .collect = gc_collect_main,
        .visit_spaces = gc_visit_spaces,
        .did_freeze = gc_did_freeze,
        .unfreeze_destination = gc_unfreeze_destination,
        .set_thresholds = gc_set_threshold,
        .get_thresholds = gc_get_threshold,
        .get_count = gc_get_count,
    },
};

static const PyGCSpec incremental = {
    .struct_size = sizeof(PyGCSpec),
    .spec_abi_version = PyGC_SPEC_ABI_VERSION,
    .abi_flags = PyGC_ABI_GIL,
    .gc_abi_tag = PyGC_ABI_TAG,
    .name = "incremental",
    .init = gc_init_incremental,
    .fini = gc_fini,
    .methods = {
        .allocated = gc_record_allocation,
        .collect = gc_collect_main,
        .visit_spaces = gc_visit_spaces,
        .did_freeze = gc_did_freeze,
        .unfreeze_destination = gc_unfreeze_destination,
        .set_thresholds = gc_set_threshold,
        .get_thresholds = gc_get_threshold,
        .get_count = gc_get_count,
    },
};

static const PyGCCatalogEntry entries[] = {
    {"legacy", &legacy},
    {"incremental", &incremental},
};

static const PyGCCatalog catalog = {
    .struct_size = sizeof(PyGCCatalog),
    .count = Py_ARRAY_LENGTH(entries),
    .entries = entries,
};

Py_EXPORTED_SYMBOL const PyGCSpec *
PyGC_GetSpec(void)
{
    return &incremental;
}

Py_EXPORTED_SYMBOL const PyGCCatalog *
PyGC_GetCatalogV1(void)
{
    return &catalog;
}
