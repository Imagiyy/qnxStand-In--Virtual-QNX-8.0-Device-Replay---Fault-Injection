/* SPDX-License-Identifier: MIT */
/*
 * test_pending.c - Host unit tests for qnx/pending.c queue, IDs, and iov shapes.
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
    memset(p1, 0, sizeof(p1));

    uint64_t id2 = pending_enqueue(&q, 1002, PENDING_HANG, 3U, 0L,
                                   NULL, 0U, NULL, NULL);
    uint64_t id3 = pending_enqueue(&q, 1003, PENDING_DELAY, 5U, 0L,
                                   p2, sizeof(p2), NULL, NULL);
    assert(id2 == 2ULL && id3 == 3ULL);
    assert(pending_queue_count(&q) == 3U);

    assert(pending_take_by_id(&q, 999ULL) == NULL);

    pending_t *got1 = pending_take_by_id(&q, id1);
    assert(got1 != NULL && got1->rcvid == 1001 && got1->nbytes == 4U);
    assert(got1->reply_buf[0] == 0xAA && got1->reply_buf[3] == 0xDD);
    assert(pending_queue_count(&q) == 2U);
    pending_entry_free(got1);

    assert(pending_take_by_id(&q, id1) == NULL);

    pending_t *got2 = pending_take_by_rcvid(&q, 1002);
    assert(got2 != NULL && got2->id == id2 && got2->kind == PENDING_HANG);
    assert(pending_queue_count(&q) == 1U);
    pending_entry_free(got2);

    pending_t *rem = pending_pop_all_head(&q);
    assert(rem != NULL && rem->id == id3 && rem->next == NULL);
    assert(pending_queue_count(&q) == 0U);
    pending_entry_free(rem);

    pending_queue_destroy(&q);
}

static void test_reply_iov_shapes(void) {
    pending_queue_t q;
    assert(pending_queue_init(&q, 10, 42) == 0);

    /* DEVCTL shape: 16-byte header + 4-byte payload -> 2 iov parts */
    uint8_t dev_hdr[16] = {0, 0, 0, 0, 0x68, 0x24, 0x57, 0x13, 4, 0, 0, 0, 0, 0, 0, 0};
    uint8_t dev_data[4] = {0x32, 0x7E, 0xF2, 0xB6};
    uint64_t id_dev = pending_enqueue_iov(&q, 2001, PENDING_DELAY, 5U, 0L,
                                          dev_hdr, sizeof(dev_hdr),
                                          dev_data, sizeof(dev_data),
                                          NULL, NULL);
    assert(id_dev == 1ULL);

    /* READ shape: data-only -> 1 iov part, status = nbytes */
    uint8_t rd_data[6] = {10, 20, 30, 40, 50, 60};
    uint64_t id_rd = pending_enqueue_iov(&q, 2002, PENDING_DELAY, 3U, 6L,
                                         NULL, 0U, rd_data, sizeof(rd_data),
                                         NULL, NULL);
    assert(id_rd == 2ULL);

    /* WRITE shape: status-only -> 0 iov parts, status = nwritten */
    uint64_t id_wr = pending_enqueue_iov(&q, 2003, PENDING_DELAY, 4U, 8L,
                                         NULL, 0U, NULL, 0U,
                                         NULL, NULL);
    assert(id_wr == 3ULL);

    pending_t *gd = pending_take_by_id(&q, id_dev);
    assert(gd != NULL && gd->op == 5U && gd->reply_status == 0L);
    assert(gd->iov_parts == 2 && gd->hdr_len == 16U && gd->data_len == 4U);
    assert(gd->iov[0].iov_len == 16U && gd->iov[1].iov_len == 4U);
    assert(memcmp(gd->iov[0].iov_base, dev_hdr, 16U) == 0);
    assert(memcmp(gd->iov[1].iov_base, dev_data, 4U) == 0);
    pending_entry_free(gd);

    pending_t *gr = pending_take_by_id(&q, id_rd);
    assert(gr != NULL && gr->op == 3U && gr->reply_status == 6L);
    assert(gr->iov_parts == 1 && gr->hdr_len == 0U && gr->data_len == 6U);
    assert(gr->iov[0].iov_len == 6U);
    assert(memcmp(gr->iov[0].iov_base, rd_data, 6U) == 0);
    pending_entry_free(gr);

    pending_t *gw = pending_take_by_id(&q, id_wr);
    assert(gw != NULL && gw->op == 4U && gw->reply_status == 8L);
    assert(gw->iov_parts == 0 && gw->nbytes == 0U);
    pending_entry_free(gw);

    pending_queue_destroy(&q);
}

int main(void) {
    test_id_alloc_and_take();
    test_reply_iov_shapes();
    printf("test_pending: all tests passed\n");
    return 0;
}
