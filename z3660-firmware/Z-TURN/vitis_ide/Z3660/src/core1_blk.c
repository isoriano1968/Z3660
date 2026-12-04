/*
 * core1_blk.c -- core 1's block files from the SD card (core1_blk.h): a
 * program on core 1 (amix-userland's c1next, the NeXT emulator) reads and
 * writes a disk image on the card a piece at a time, as the 060's SCSI
 * (scsi/scsi.c) reads its hard files.  The image's name is a path on the
 * data volume (1:), else on the boot volume (0:).
 *
 * The main loop calls c1bk_poll() every turn: one uncached word when
 * nothing is asked.  A read or write is done C1BK_STEP bytes a turn, so the
 * 060's own accesses to the board (RTG, SCSI, the network) wait no longer
 * than for one of its SCSI blocks.
 *
 * The page (0x07A MB: uncached here) and the buffer (0x074 MB: write-through
 * here, uncached on core 1): the buffer's lines are dropped before core 0
 * reads what core 1 wrote, and pushed out after FatFs wrote into it.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "xil_cache.h"
#include "ff.h"
#include "memorymap.h"
#include "core1_blk.h"

#define C1BK_STEP   0x4000U     /* bytes a main loop turn */

static volatile uint32_t *const bk = (volatile uint32_t *)(RTG_BASE + C1BK_OFF);
static uint8_t *const buf = (uint8_t *)(RTG_BASE + C1BK_BUF_OFF);

static struct {
   FIL fil;
   int used;
} files[C1BK_MAX_HANDLES];

/* the request in progress (a read or write over several turns) */
static struct {
   int active;
   uint32_t req, op, handle, len, done;
   FSIZE_t off;
} cur;
static uint32_t last_req;

static uint32_t get(int w) { return __builtin_bswap32(bk[w]); }
static void put(int w, uint32_t v) { bk[w] = __builtin_bswap32(v); }

static void finish(int32_t status)
{
   put(C1BK_W_STATUS, (uint32_t)status);
   put(C1BK_W_SERVED, get(C1BK_W_SERVED) + 1);
   __asm__ volatile ("dmb sy" ::: "memory");     /* the results before the answer */
   put(C1BK_W_ACK, cur.req);
   last_req = cur.req;
   cur.active = 0;
}

static void close_all(void)
{
   int i;

   for (i = 0; i < C1BK_MAX_HANDLES; i++)
      if (files[i].used) {
         f_close(&files[i].fil);
         files[i].used = 0;
      }
}

/* the name core 1 gave, on volume 1:, else 0: */
static FRESULT open_or_stat(int op, int wr, int h, FSIZE_t *size)
{
   char name[C1BK_NAME_LEN], path[C1BK_NAME_LEN + 4];
   const char *vols[2] = { "1:", "0:" };
   FRESULT r = FR_NO_FILE;
   int i, v;

   for (i = 0; i < C1BK_NAME_LEN - 1; i++)
      if (!(name[i] = *(volatile char *)(RTG_BASE + C1BK_OFF + C1BK_NAME_OFF + i)))
         break;
   name[i] = 0;
   for (v = 0; v < 2; v++) {
      snprintf(path, sizeof(path), "%s%s%s", vols[v], name[0] == '/' ? "" : "/", name);
      if (op == C1BK_OP_SIZE) {
         FILINFO fno;

         r = f_stat(path, &fno);
         if (r == FR_OK)
            *size = fno.fsize;
      } else {
         r = f_open(&files[h].fil, path, FA_READ | (wr ? FA_WRITE : 0) | FA_OPEN_EXISTING);
         if (r == FR_OK)
            *size = f_size(&files[h].fil);
      }
      if (r == FR_OK) {
         if (op == C1BK_OP_OPEN)
            printf("core 1: %s opened%s, %lu MB\n", path, wr ? "" : " (read only)",
                   (unsigned long)(*size >> 20));
         break;
      }
   }
   return r;
}

static void start(void)
{
   FSIZE_t size = 0;
   uint32_t h;
   int i;

   cur.req = get(C1BK_W_REQ);
   cur.op = get(C1BK_W_OP);
   cur.handle = h = get(C1BK_W_HANDLE);
   switch (cur.op) {
   case C1BK_OP_OPEN:
   case C1BK_OP_SIZE:
      for (i = 0; i < C1BK_MAX_HANDLES && files[i].used; i++)
         ;
      if (cur.op == C1BK_OP_OPEN && i == C1BK_MAX_HANDLES) {
         finish(C1BK_E_NOMEM);
         return;
      }
      if (open_or_stat((int)cur.op, get(C1BK_W_ARG) != 0, i < C1BK_MAX_HANDLES ? i : 0, &size) != FR_OK) {
         finish(C1BK_E_NOENT);
         return;
      }
      put(C1BK_W_RES_SIZE_HI, (uint32_t)((uint64_t)size >> 32));
      put(C1BK_W_RES_SIZE_LO, (uint32_t)size);
      if (cur.op == C1BK_OP_OPEN) {
         files[i].used = 1;
         put(C1BK_W_RES_HANDLE, (uint32_t)i);
      }
      finish(C1BK_E_OK);
      return;
   case C1BK_OP_CLOSE:
   case C1BK_OP_SYNC:
   case C1BK_OP_READ:
   case C1BK_OP_WRITE:
      if (h >= C1BK_MAX_HANDLES || !files[h].used) {
         finish(C1BK_E_BADF);
         return;
      }
      if (cur.op == C1BK_OP_CLOSE) {
         f_close(&files[h].fil);
         files[h].used = 0;
         finish(C1BK_E_OK);
         return;
      }
      if (cur.op == C1BK_OP_SYNC) {
         finish(f_sync(&files[h].fil) == FR_OK ? C1BK_E_OK : C1BK_E_IO);
         return;
      }
      cur.off = (FSIZE_t)get(C1BK_W_OFF_HI) << 32 | get(C1BK_W_OFF_LO);
      cur.len = get(C1BK_W_LEN);
      cur.done = 0;
      if (cur.len > C1BK_BUF_SIZE) {
         finish(C1BK_E_INVAL);
         return;
      }
      if (f_lseek(&files[h].fil, cur.off) != FR_OK) {
         finish(C1BK_E_IO);
         return;
      }
      if (cur.op == C1BK_OP_WRITE)        /* what core 1 wrote, not old lines */
         Xil_DCacheInvalidateRange((INTPTR)buf, cur.len);
      cur.active = 1;
      return;
   default:
      finish(C1BK_E_INVAL);
   }
}

/* a piece of the read or write in progress */
static void step(void)
{
   const uint32_t n = cur.len - cur.done < C1BK_STEP ? cur.len - cur.done : C1BK_STEP;
   FIL *f = &files[cur.handle].fil;
   UINT got = 0;
   FRESULT r;

   if (cur.op == C1BK_OP_READ) {
      r = f_read(f, buf + cur.done, n, &got);
      Xil_DCacheFlushRange((INTPTR)(buf + cur.done), n);
   } else
      r = f_write(f, buf + cur.done, n, &got);
   if (r != FR_OK) {
      finish(C1BK_E_IO);
      return;
   }
   cur.done += got;
   if (got < n || cur.done == cur.len) {  /* the end of the file, or all of it */
      put(C1BK_W_RES_LEN, cur.done);
      finish(C1BK_E_OK);
   }
}

void c1bk_poll(void)
{
   uint32_t req;

   if (cur.active) {
      step();
      return;
   }
   if (get(C1BK_W_MAGIC) != C1BK_MAGIC || get(C1BK_W_TARGET) != C1BK_TARGET_CORE0)
      return;
   req = get(C1BK_W_REQ);
   if (req == get(C1BK_W_ACK))
      return;
   if (req < last_req)                    /* core 1's client started again: its files are gone */
      close_all();
   start();
}
