// The FFT is held up on purpose; the check must agree with what is really in the ring afterwards.
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include "misc.h"
#include "filter.h"
enum { L=19200, M=4801, N=L+M-1 };
static _Atomic int Stall_ms; static int job,truth;
static void nap(double s){ struct timespec t={(time_t)s,(long)((s-(time_t)s)*1e9)}; nanosleep(&t,NULL); }
void __real_fftwf_execute_dft_r2c(fftwf_plan p,float *in,fftwf_complex *out);
void __wrap_fftwf_execute_dft_r2c(fftwf_plan p,float *in,fftwf_complex *out){
  nap(atomic_load(&Stall_ms)*1e-3);
  __real_fftwf_execute_dft_r2c(p,in,out);
  long const first=(long)job*L-(M-1);        // the ramp value this block must begin with
  if(job>0 && in[0]!=(float)first) truth++;  // the oldest sample is always overwritten first
  job++;
}
int main(int argc,char **argv){
  (void)argc; int const stall=atoi(argv[1]), from=200, to=from+atoi(argv[2]);
  static struct filter_in f; create_filter_input(&f,L,M,REAL,4);
  static float buf[4800]; long n=0;
  for(int b=0;b<400;b++){
    atomic_store(&Stall_ms,b>=from && b<to ? stall : 0);
    for(int k=0;k<4;k++){ for(int i=0;i<4800;i++) buf[i]=(float)n++; write_rfilter(&f,buf,4800); nap(0.00125); }
  }
  nap(1.5); printf("stall %d ms x %d blocks: jobs %d, really overwritten %d\n",stall,to-from,job,truth); return 0;
}
