// Test hook: lose exactly N A/D samples on command, as if the A/D bus or its clock had
// skipped them, to check that a slip detector downstream finds and counts them.
// Off unless the config names a command file; see drop-test-file in rx888.c.
// HamSCI, December 2026
#ifndef _DROP_TEST_H
#define _DROP_TEST_H 1

#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The sample converters take multiples of this many samples, so a drop leaves a remainder
// that waits for the next transfer
enum { DROP_TEST_UNIT = 16 };
#define DROP_TEST_MAX 100000000L // most samples one command may drop

struct drop_test {
  _Atomic long request;  // samples to drop, set by the command reader, taken by the callback
  long skip;             // samples of the current drop still to lose
  int carried;           // samples held over, < DROP_TEST_UNIT
  int staged;            // samples in stage, held over and new
  int16_t *stage;        // carried samples, then the transfer's
  int stage_size;        // in samples
  uint64_t dropped;      // total
};

static inline int drop_test_init(struct drop_test * const d,int const transfer_samples){
  memset(d,0,sizeof *d);
  d->stage_size = transfer_samples + DROP_TEST_UNIT;
  d->stage = malloc(d->stage_size * sizeof *d->stage);
  return d->stage == NULL ? -1 : 0;
}

// Take one transfer of *count samples; return where the samples to use are, and set *count to
// how many. *started is set to the size of a drop that begins at the transfer's first sample.
// With no drop due and nothing held over, the transfer passes through untouched
static inline int16_t const *drop_test_apply(struct drop_test * const d,int16_t const * const in,
					     int * const count,long * const started){
  *started = 0;
  if(d->stage == NULL || *count <= 0 || *count + DROP_TEST_UNIT > d->stage_size)
    return in;
  if(d->skip == 0){
    *started = atomic_exchange(&d->request,0);
    d->skip = *started;
  }
  if(d->skip == 0 && d->carried == 0)
    return in;

  int const lose = d->skip < *count ? (int)d->skip : *count;
  d->skip -= lose;
  d->dropped += lose;
  int const keep = *count - lose;
  memcpy(d->stage + d->carried,in + lose,keep * sizeof *in);
  d->staged = d->carried + keep;
  *count = d->staged - d->staged % DROP_TEST_UNIT;
  return d->stage;
}

// Call with what drop_test_apply() returned once those samples have been used
static inline void drop_test_done(struct drop_test * const d,int16_t const * const used,int const count){
  if(d->stage == NULL || used != d->stage)
    return;
  d->carried = d->staged - count;
  memmove(d->stage,d->stage + count,d->carried * sizeof *d->stage);
}

// Read one command: a file holding the number of samples to drop. The file is removed, so each
// command runs once. Returns the number, 0 if there is no command, -1 if it made no sense
static inline long drop_test_command(char const * const path){
  FILE * const fp = fopen(path,"r");
  if(fp == NULL)
    return 0;
  long n = 0;
  char extra;
  int const fields = fscanf(fp,"%ld %c",&n,&extra);
  fclose(fp);
  if(unlink(path) != 0)
    return -1; // it would run again every second
  return (fields == 1 && n > 0 && n <= DROP_TEST_MAX) ? n : -1;
}
#endif
