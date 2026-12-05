/*
 * test_pending.c - Host unit tests for qnx/pending.c queue and ID allocation.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../qnx/pending.c"

static void test_id_alloc_and_take(void) {
    pending_queue_t q;
    assert(pending_queue_init(&q, 10, 42) == 0);
    assert(pending_queue_count(&q) == 0U);

    uint8_t p1[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    uint8_t p2[3] = {0x11, 0x22, 0x33};

    pending_t *e1 = NULL;
    uint64_t id1 = pending_enqueue(&q, 1001, PENDING_DELAY, 3U, 4L,
                                   p1, sizeof(p1), NULL, &e1);
    assert(id1 == 1ULL && e1 != NULL);

    /* Mutate source buffer to prove heap copy is independent */
    memset(p1, 0, sizeof(p1));

    uint64_t id2 = pending_enqueue(&q, 1002, PENDING_HANG, 3U, 0L,
                                   NULL, 0U, NULL, NULL);
    uint64_t id3 = pending_enqueue(&q, 1003, PENDING_DELAY, 5U, 0L,
                                   p2, sizeof(p2), NULL, NULL);
    assert(id2 == 2ULL && id3 == 3ULL);
    assert(pending_queue_count(&q) == 3U);

    /* Unknown ID returns NULL (stale pulse ignored) */
    assert(pending_take_by_id(&q, 999ULL) == NULL);

    /* Take by ID pops exact entry and keeps copied payload intact */
    pending_t *got1 = pending_take_by_id(&q, id1);
    assert(got1 != NULL && got1->rcvid == 1001 && got1->nbytes == 4U);
    assert(got1->reply_buf[0] == 0xAA && got1->reply_buf[3] == 0xDD);
    assert(pending_queue_count(&q) == 2U);
    pending_entry_free(got1);

    /* Double-take same ID returns NULL */
    assert(pending_take_by_id(&q, id1) == NULL);

    /* Take by rcvid removes matching entry (io_unblock path) */
    pending_t *got2 = pending_take_by_rcvid(&q, 1002);
    assert(got2 != NULL && got2->id == id2 && got2->kind == PENDING_HANG);
    assert(pending_queue_count(&q) == 1U);
    pending_entry_free(got2);

    /* Drain remaining entries */
    pending_t *rem = pending_pop_all_head(&q);
    assert(rem != NULL && rem->id == id3 && rem->next == NULL);
    assert(pending_queue_count(&q) == 0U);
    pending_entry_free(rem);

    pending_queue_destroy(&q);
}

int main(void) {
    test_id_alloc_and_take();
    printf("test_pending: all tests passed\n");
    return 0;
}

