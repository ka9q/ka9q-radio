// Unit tests: execute_filter_output() falling 2+ ring lengths behind, and skip_output()
// The skipped blocks must be reported in blocks_skipped, counted once in block_drops,
// and become an RTP timestamp jump (with the marker bit) on the output side
// make filter_skip_test && ./filter_skip_test ; exits 0 when every test passes
#undef NDEBUG
#include <assert.h>
#include <complex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "filter.h"
#include "radio.h"
#include "rtp.h"

// Normally defined in radio.c
double Blocktime = 0.02;
int Output_fd = -1;
int Output_fd0 = -1;

#define L 480   // input block
#define M 161   // N = 640
#define OLEN 48 // output block
#define ND 4

static void setup(struct filter_in *in,struct filter_out *out){
  memset(in,0,sizeof *in);
  memset(out,0,sizeof *out);
  assert(create_filter_input(in,L,M,COMPLEX,ND) == 0);
  in->perform_inline = true; // run each FFT here, in order: no worker threads
  assert(create_filter_output(out,in,OLEN,COMPLEX) == 0);
  assert(set_filter(out,-0.4,0.4,11.0) == 0);
}
static void teardown(struct filter_in *in,struct filter_out *out){
  delete_filter_output(out);
  delete_filter_input(in);
}
static void run_input(struct filter_in *in,int n){
  for(int i = 0; i < n; i++)
    assert(execute_filter_input(in) == 0);
}

// 2*ND + 2 blocks in with no output: the slave's slot holds the job 2*ND ahead
static void test_far_behind(void){
  struct filter_in in;
  struct filter_out out;
  setup(&in,&out);
  run_input(&in,1);
  execute_filter_output(&out,0);
  assert(out.blocks_skipped == 0 && out.block_drops == 0 && out.sample_index == 0);
  run_input(&in,2*ND + 2); // jobs 1..10; slot 1 now holds job 9
  execute_filter_output(&out,0);
  assert(out.blocks_skipped == 2*ND);
  assert(out.block_drops == 2*ND);
  assert(out.sample_index == (uint64_t)(1 + 2*ND) * L); // the skip covers the hole in input time exactly
  // A call that returns early must not leave the last skip for downconvert() to apply again
  struct filter_in * const saved = out.master;
  out.master = NULL; // transient in radiod
  assert(execute_filter_output(&out,0) == -1);
  assert(out.blocks_skipped == 0 && out.block_drops == 2*ND);
  out.master = saved;
  execute_filter_output(&out,0); // job 10, in step again
  assert(out.blocks_skipped == 0 && out.block_drops == 2*ND);
  assert(out.sample_index == (uint64_t)(2 + 2*ND) * L);
  teardown(&in,&out);
  printf("test_far_behind: pass\n");
}

// 1-2 ring lengths behind: a block of zeros keeps time, so nothing is skipped
static void test_lapped_zero_block(void){
  struct filter_in in;
  struct filter_out out;
  setup(&in,&out);
  run_input(&in,1);
  execute_filter_output(&out,0);
  run_input(&in,ND + 1); // jobs 1..5; slot 1 holds job 5
  execute_filter_output(&out,0);
  assert(out.blocks_skipped == 0);
  assert(out.block_drops == 1);
  for(int i = 0; i < OLEN; i++)
    assert(out.output.c[i] == 0);
  teardown(&in,&out);
  printf("test_lapped_zero_block: pass\n");
}

// Any schedule: blocks emitted (real or zero) plus blocks skipped always equal input time,
// and every drop is either one zero block or one skipped block
static void test_time_invariant(void){
  struct filter_in in;
  struct filter_out out;
  setup(&in,&out);
  uint32_t rng = 12345;
  unsigned n_in = 0, emitted = 0, skipped = 0, zeros = 0, skips = 0;
  for(int step = 0; step < 20000; step++){
    rng = rng * 1103515245u + 12345u;
    int k = (rng >> 16) % 16; // 0..15 blocks in: on time, lapped, or far behind
    if(k > 3 && ((rng >> 8) & 1))
      k = 1;
    run_input(&in,k);
    n_in += k;
    if((int)(n_in - out.next_jobnum) <= 0)
      continue; // nothing to read; it would block
    unsigned const drops = out.block_drops;
    execute_filter_output(&out,0);
    emitted++;
    skipped += out.blocks_skipped;
    if(out.blocks_skipped > 0)
      skips++;
    assert(out.block_drops - drops == out.blocks_skipped || (out.blocks_skipped == 0 && out.block_drops - drops == 1));
    if(out.block_drops - drops == 1 && out.blocks_skipped == 0){
      zeros++;
      continue; // zero block: sample_index not updated
    }
    assert((uint64_t)(emitted + skipped) * L == out.sample_index + L);
    assert(out.next_jobnum == emitted + skipped);
  }
  assert(out.block_drops == skipped + zeros);
  assert(zeros > 0 && skips > 0); // both paths exercised
  teardown(&in,&out);
  printf("test_time_invariant: pass (%u blocks, %u zero, %u skips of %u blocks)\n",emitted,zeros,skips,skipped);
}

// skip_output(): queued frames go out first on their own timestamp, then RTP jumps by the skipped
// time and the next packet carries the marker bit
static void test_skip_output_rtp(void){
  int const rx = socket(AF_INET,SOCK_DGRAM,0);
  assert(rx >= 0);
  struct sockaddr_in sin = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = 0 };
  assert(bind(rx,(struct sockaddr *)&sin,sizeof sin) == 0);
  socklen_t sl = sizeof sin;
  assert(getsockname(rx,(struct sockaddr *)&sin,&sl) == 0);
  Output_fd0 = socket(AF_INET,SOCK_DGRAM,0);
  assert(Output_fd0 >= 0);

  static chan_t chan; // large
  memset(&chan,0,sizeof chan);
  chan.output.samprate = 24000;
  chan.output.channels = 1;
  chan.output.encoding = S16BE;
  chan.output.maxdelay = 5;
  chan.output.ttl = 0;
  memcpy(&chan.output.dest_socket,&sin,sizeof sin);
  chan.output.rtp.timestamp = 1000;
  int const per_block = 480; // 24 kHz * 20 ms

  float buf[2000];
  memset(buf,0,sizeof buf);
  send_output(&chan,buf,100,false); // short of a packet: queued
  assert(chan.output.queue_length == 100);
  skip_output(&chan,3);
  assert(chan.output.queue_length == 0);
  assert(chan.output.rtp.timestamp == 1000 + 100 + 3*per_block);
  assert(chan.output.silent);
  send_output(&chan,buf,per_block,false); // flushed whole: queue_age expires at maxdelay
  send_output(&chan,NULL,0,false);

  uint8_t pkt[PKTSIZE];
  struct rtp_header h;
  ssize_t n = recv(rx,pkt,sizeof pkt,0);
  assert(n > 0);
  ntoh_rtp(&h,pkt);
  assert(h.timestamp == 1000 && !h.marker); // queued frames keep their time
  n = recv(rx,pkt,sizeof pkt,0);
  assert(n > 0);
  ntoh_rtp(&h,pkt);
  assert(h.timestamp == 1000 + 100 + 3*per_block && h.marker); // after the hole, flagged
  assert(chan.output.rtp.timestamp == 1000 + 100 + 4*per_block);

  // Opus counts at 48 kHz whatever the output rate
  memset(&chan,0,sizeof chan);
  chan.output.samprate = 24000;
  chan.output.channels = 1;
  chan.output.encoding = OPUS;
  skip_output(&chan,5);
  assert(chan.output.rtp.timestamp == 5 * 960);
  skip_output(&chan,0);
  assert(chan.output.rtp.timestamp == 5 * 960);

  close(Output_fd0);
  close(rx);
  printf("test_skip_output_rtp: pass\n");
}

int main(void){
  N_worker_threads = 0;
  test_far_behind();
  test_lapped_zero_block();
  test_time_invariant();
  test_skip_output_rtp();
  printf("all filter skip tests passed\n");
  return 0;
}
