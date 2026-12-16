// Check src/drop_test.h: every sample but the dropped ones comes out once, in order.
// cc -std=gnu11 -Wall -Wextra -fsanitize=address,undefined -o /tmp/dtc tests/test_drop_test.c && /tmp/dtc
#undef NDEBUG
#include <assert.h>
#include "../src/drop_test.h"

enum { XFER = 4096 };

static void run(long const n,int const at_transfer,int const transfers,int const short_at){
  struct drop_test d;
  assert(drop_test_init(&d,XFER) == 0);
  int16_t in[XFER];
  long fed = 0, used = 0, start = -1;
  for(int t = 0; t < transfers; t++){
    int const given = t == short_at ? XFER - 512 : XFER;
    for(int i = 0; i < given; i++)
      in[i] = (int16_t)(fed + i);
    if(t == at_transfer)
      atomic_store(&d.request,n);
    long started;
    int count = given;
    int16_t const * const p = drop_test_apply(&d,in,&count,&started);
    assert(count % DROP_TEST_UNIT == 0 && count >= 0);
    if(started){
      assert(started == n && start < 0);
      start = fed;
    }
    if(start < 0)
      assert(p == in); // untouched until the first command
    for(int i = 0; i < count; i++, used++){
      long const want = start >= 0 && used >= start ? used + n : used;
      assert(p[i] == (int16_t)want);
    }
    drop_test_done(&d,p,count);
    fed += given;
  }
  assert(start == (long)at_transfer * XFER && d.skip == 0);
  assert(d.dropped == (uint64_t)n && fed - used - d.carried == n);
  assert(d.carried < DROP_TEST_UNIT);
  free(d.stage);
}

static long command(char const * const text){
  char const * const path = "drop-test-check.cmd";
  FILE * const fp = fopen(path,"w");
  assert(fp != NULL);
  fputs(text,fp);
  fclose(fp);
  long const n = drop_test_command(path);
  assert(access(path,F_OK) != 0); // runs once
  return n;
}

int main(void){
  long const sizes[] = {1,2,3,10,15,16,17,20,1000,XFER - 1,XFER,XFER + 1,3 * XFER + 7};
  for(size_t i = 0; i < sizeof sizes / sizeof *sizes; i++){
    run(sizes[i],3,40,-1);
    run(sizes[i],3,40,9); // with a short transfer later on
  }
  assert(drop_test_command("no-such-file") == 0);
  assert(command("1\n") == 1 && command("1000") == 1000);
  assert(command("0") == -1 && command("-3") == -1 && command("x") == -1);
  assert(command("5 6") == -1 && command("") == -1);
  puts("drop_test: ok");
  return 0;
}
