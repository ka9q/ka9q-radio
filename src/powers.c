// read FFT bin energies from spectrum pseudo-demod and format similar to rtl_power - out of date
// Copyright 2023 Phil Karn, KA9Q
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <unistd.h>
#include <string.h>
#include <assert.h>
#include <getopt.h>
#include <sysexits.h>
#include <fcntl.h>
#include <errno.h>

#include "misc.h"
#include "status.h"
#include "multicast.h"
#include "radio.h"
#include "timing.h"

struct sockaddr_storage Metadata_dest_socket;      // Dest of metadata (typically multicast)
struct sockaddr_storage Metadata_source_socket;      // Source of metadata
int IP_tos;
int Mcast_ttl = 1;
const char *App_path;
const char *Target;
int Verbose;
uint32_t Ssrc;
char Iface[1024]; // Multicast interface to talk to front end
int Status_fd = -1;
int64_t Timeout = BILLION; // Retransmission timeout
bool Details;   // Output bin, frequency, power, newline
char const *Source;
struct sockaddr_storage *Source_socket;

static char const Optstring[] = "a:b:c:C:df:hi:o:s:T:vVw:";
static struct  option Options[] = {
  {"average", required_argument, NULL, 'a'},
  {"bins", required_argument, NULL, 'b'},
  {"count", required_argument, NULL, 'c'},
  {"crossover", required_argument, NULL, 'C'},
  {"details", no_argument, NULL, 'd'},
  {"frequency", required_argument, NULL, 'f'},
  {"help", no_argument, NULL, 'h'},
  {"interval", required_argument, NULL, 'i'},
  {"source", required_argument, NULL, 'o'},
  {"ssrc", required_argument, NULL, 's'},
  {"timeout", required_argument, NULL, 'T'},
  {"verbose", no_argument, NULL, 'v'},
  {"version", no_argument, NULL, 'V'},
  {"bin-width", required_argument, NULL, 'w'},
  {NULL, 0, NULL, 0},
};


int extract_powers(float *power,int npower,uint64_t *time,double *freq,float *rbw,int *avg,int32_t const ssrc,uint8_t const * const buffer,size_t length);

void help(){
  fprintf(stderr,"Usage: %s [-v|--verbose] [-V|--version] [-f|--frequency freq] [-w|--bin-width rbw] [-b|--bins bins] [-a|--average n] [-c|--count count] [-i|--interval interval] [-T|--timeout timeout] [-d|--details] -s|--ssrc ssrc mcast_addr [-o|--source <source name-or-address>\n",App_path);
  exit(1);
}

int main(int argc,char *argv[]){
  App_path = argv[0];
  int count = 1;     // Number of updates. -1 means infinite
  float interval = 5; // Period between updates, sec
  double frequency = -1;
  int bins = 0;
  int average = 1;
  float rbw = 0;
  // The default, but specify it explicitly. If rbw > crossover, use wideband mode. If rbw <= crossover, use narrowband
  // this affects how averaging is done
  float crossover = 200;
  float overlap = 0; // fixed for now
  {
    int c;
    while((c = getopt_long(argc,argv,Optstring,Options,NULL)) != -1){
      switch(c){
      case 'a':
	average = abs(atoi(optarg));
	break;
      case 'b':
	bins = abs(atoi(optarg));
	break;
      case 'c':
	count = atoi(optarg);
	break;
      case 'C':
	crossover = fabsf(strtof(optarg,NULL));
	break;
      case 'd':
	Details = true;
	break;
      case 'f':
	frequency = fabs(parse_frequency(optarg,true));
	break;
      case 'h':
	help();
	break;
      case 'i':
	interval = fabsf(strtof(optarg,NULL));
	break;
      case 's':
	Ssrc = atoi(optarg); // Send to specific SSRC
	break;
      case 'T':
	Timeout = (int64_t)(BILLION * strtod(optarg,NULL)); // Retransmission timeout
	break;
      case 'v':
	Verbose++;
	break;
      case 'w':
	rbw = fabsf(strtof(optarg,NULL));
	break;
      case 'V':
	VERSION();
	exit(EX_OK);
      case 'o':
	Source = optarg;
	break;
      default:
	fprintf(stdout,"Unknown option %c\n",c);
	help();
	break;
      }
    }
  }
  if(argc <= optind)
    help();

  Target = argv[optind];
  if(Ssrc == 0){
    Ssrc = random() & 0xffffffff;
    if(Ssrc == 0 || Ssrc == 0xffffffff) // reserved
      Ssrc = 12345678; // unlikely
  }
  bool const wideband = rbw > crossover ? true : false;
  float averaging_time = average / rbw; // total time span required; forget overlap for now
  int piece_average = average;
  int pieces = 1;
  if(wideband && averaging_time > 0.08){
    // Wideband averaging is limited to A/D data in the ring buffer, usually 80 ms. Parameterize this?
    piece_average = (int)floor(0.08 * rbw);
    pieces = average/piece_average;
  }
  resolve_mcast(Target,&Metadata_dest_socket,DEFAULT_STAT_PORT,Iface,sizeof(Iface),0);
  if(Verbose)
    fprintf(stderr,"Resolved %s -> %s\n",Target,formatsock(&Metadata_dest_socket,false));

  if(Source != NULL){
    Source_socket = calloc(1,sizeof(struct sockaddr_storage));
    assert(Source_socket != NULL);
    if(Verbose)
      fprintf(stdout,"Resolving source %s\n",Source);
    resolve_mcast(Source,Source_socket,0,NULL,0,0);
  }
  Status_fd = listen_mcast(Source_socket,&Metadata_dest_socket,Iface);
  if(Status_fd == -1){
    fprintf(stderr,"Can't listen to mcast status %s\n",Target);
    exit(1);
  }
  int Ctl_fd = output_mcast(&Metadata_dest_socket,Iface,Mcast_ttl,IP_tos);
  if(Ctl_fd == -1){
    fprintf(stderr,"connect to mcast control failed: %s\n",strerror(errno));
    exit(1);
  }
  // Send command to set up the channel?? Or do in a separate command? We'd like to reuse the same demod & ssrc,
  // which is hard to do in one command, as we'd have to stash the ssrc somewhere.
  while(true){
    float powers[PKTSIZE / sizeof(float)]; // floats in a max size IP packet
    uint64_t time = 0;
    double r_freq = 0;
    float r_rbw = 0;
    int r_avg = 0;
    size_t npower = 0;
    int tot_avg =0;

    memset(powers,0,sizeof powers); // Reset for a new averaging
    while(tot_avg < average){
      // Iterate however many times are needed to get the averaging we need
      uint8_t buffer[PKTSIZE];
      uint8_t *bp = buffer;
      *bp++ = 1; // Command

      encode_int(&bp,OUTPUT_SSRC,Ssrc);
      uint32_t tag = (uint32_t)random();
      encode_int(&bp,COMMAND_TAG,tag);
      encode_int(&bp,DEMOD_TYPE,SPECT_DEMOD);
      encode_int(&bp,LIFETIME,interval * 2 * 50); // twice the polling interval
      if(frequency >= 0)
	encode_double(&bp,RADIO_FREQUENCY,frequency); // 0 frequency means terminate
      if(bins > 0)
	encode_int(&bp,BIN_COUNT,bins);
      if(rbw > 0)
	encode_float(&bp,RESOLUTION_BW,rbw);
      if(crossover >= 0)
	encode_float(&bp,CROSSOVER,crossover);
      encode_int(&bp,SPECTRUM_AVG,average);
      encode_float(&bp,SPECTRUM_OVERLAP,overlap);
      encode_eol(&bp);
      ssize_t const command_len = bp - buffer;
      if(Verbose > 1){
	fprintf(stderr,"Sent:");
	dump_metadata(stderr,buffer+1,command_len-1,Details);
      }
      socklen_t const slen = Metadata_dest_socket.ss_family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
      if(sendto(Ctl_fd, buffer, command_len, 0, (struct sockaddr *)&Metadata_dest_socket, slen) != command_len){
	perror("command send");
	usleep(10000); // 10 millisec
	goto again;
      }
      // The deadline starts at 1 sec after a command
      int64_t send_time = gps_time_ns();
      int64_t deadline = send_time + Timeout;

      ssize_t length = 0;
      do {
	// Wait for a reply to our query
	// ignore all other packets on group without changing deadline
	fd_set fdset;
	FD_ZERO(&fdset);
	FD_SET(Status_fd,&fdset);
	int n = Status_fd + 1;
	int64_t timeout = deadline - gps_time_ns();
	// Immediate poll if timeout is negative
	if(timeout < 0)
	  timeout = 0;
	struct timespec ts;
	ns2ts(&ts,timeout);
	n = pselect(n,&fdset,NULL,NULL,&ts,NULL);
	if(n <= 0 && timeout == 0)
	  goto again; // no response before timeout
	if(!FD_ISSET(Status_fd,&fdset))
	  continue; // Keep listening until we get a packet

	// Read message on the multicast group
	socklen_t ssize = sizeof(Metadata_source_socket);
	length = recvfrom(Status_fd,buffer,sizeof(buffer),0,(struct sockaddr *)&Metadata_source_socket,&ssize);

	// Ignore invalid packets, non-status packets, packets re other SSRCs and packets not in response to our polls
	// Should we insist on the same command tag, or accept any "recent" status packet, e.g., triggered by the control program?
	// This is needed because an initial delay in joining multicast groups produces a burst of buffered responses; investigate this
      } while(length < 2 || (enum pkt_type)buffer[0] != STATUS || Ssrc != get_ssrc(buffer+1,length-1) || tag != get_tag(buffer+1,length-1));

      if(Verbose > 1){
	fprintf(stderr,"Received:");
	dump_metadata(stderr,buffer+1,length-1,Details);
      }
      float power_tmp[PKTSIZE / sizeof(float)]; // floats in a max size IP packet
      int const n = extract_powers(power_tmp,sizeof powers / sizeof powers[0], &time,&r_freq,&r_rbw,&r_avg,Ssrc,buffer+1,length-1);
      if(n <= 0){ // Negative on error, which the unsigned npower can't hold
	usleep(10000); // 10 millisec
	continue; // probably doesn't contain bin data yet
      }
      npower = n;
      for(unsigned i=0; i < npower; i++){
	float p = power_tmp[i];
	if(isfinite(p))
	  powers[i] += p;
      }
      tot_avg += r_avg; // Number of FFTs actually averaged

      // Wait for fresh A/D data
      // Use the resolution bandwidth radiod reports; ours is 0 unless -w was given
      int64_t const timeout = r_rbw > 0 ? send_time - gps_time_ns() + (int64_t)(BILLION * (double)r_avg / r_rbw) : 0;
      if(timeout > 0)
	usleep(timeout/1000);
    again:;
    }
    // Normalize
    float scale = 1.f / pieces;
    for(unsigned i=0; i < npower; i++)
      powers[i] *= scale;

    // Note from VK5QI:
    // the output format from that utility matches that produced by rtl_power, which is:
    //2022-04-02, 16:24:55, 400050181, 401524819, 450.13, 296, -52.95, -53.27, -53.26, -53.24, -53.40, <many more points here>
    // date, time, start_frequency, stop_frequency, bin_size_hz, number_bins, data0, data1, data2

    // **************Process here ***************
    char gps[1024];
    printf("%s,",format_gpstime_iso8601(gps,sizeof(gps),time));

    // Frequencies below center; note integer round-up, e.g, 65 -> 33; 64 -> 32
    // npower odd: emit N/2+1....N-1 0....N/2 (division truncating to integer)
    // npower even: emit N/2....N-1 0....N/2-1
    size_t const first_neg_bin = (npower + 1)/2; // round up, e.g., 64->32, 65 -> 33, 66 -> 33
    double base = r_freq - r_rbw * (npower/2); // integer truncation (round down), e.g., 64-> 32, 65 -> 32
    printf(" %.0lf, %.0lf, %.0f, %llu",
	   base, base + r_rbw * (npower-1), r_rbw, (long long unsigned)npower);

    // Find lowest non-zero entry, use the same for zero power to avoid -infinity dB
    // Zero power in any bin is unlikely unless they're all zero, but handle it anyway
    float lowest = INFINITY;
    for(size_t i=0; i < npower; i++){
      if(powers[i] < 0){
	fprintf(stderr,"Invalid power %g in response\n",powers[i]);
	usleep(10000); // 10 millisec
	goto again; // negative powers are invalid
      }
      if(powers[i] > 0 && powers[i] < lowest)
	lowest = powers[i];
    }
    float const min_db = lowest != INFINITY ? power2dB(lowest) : 0;

    if (Details){
      // Frequencies below center
      printf("\n");
      for(size_t i=first_neg_bin ; i < npower; i++){
	printf("%llu %lf %.2f\n",(long long unsigned)i,base,(powers[i] == 0) ? min_db : power2dB(powers[i]));
	base += r_rbw;
      }
      // Frequencies above center
      for(size_t i=0; i < first_neg_bin; i++){
	printf("%llu %lf %.2f\n",(long long unsigned)i,base,(powers[i] == 0) ? min_db : power2dB(powers[i]));
	base += r_rbw;
      }
    } else {
      for(size_t i= first_neg_bin; i < npower; i++)
	printf(", %.2f",(powers[i] == 0) ? min_db : power2dB(powers[i]));
      // Frequencies above center
      for(size_t i=0; i < first_neg_bin; i++)
	printf(", %.2f",(powers[i] == 0) ? min_db : power2dB(powers[i]));
    }
    printf("\n");
    if(--count == 0)
      break;


    // need to add randomized wait and avoidance of poll if response elicited by other poller (eg., control) comes in first
    // And if we decide to use those responses (currently blocked by command tag check)
    usleep((useconds_t)(interval * 1e6));
  }
  exit(0);
}

// Decode only those status fields relevant to spectrum measurement
// Return number of bins
int extract_powers(float *power,int npower,uint64_t *time,double *freq,float *rbw,int32_t *avg,int32_t const ssrc,uint8_t const * const buffer,size_t length){
#if 0  // use later
  float l_lo1 = 0,l_lo2 = 0;
#endif
  int l_ccount = 0;
  uint8_t const *cp = buffer;
  int l_count = 0;

  while(cp < &buffer[length]){
    enum status_type const type = *cp++; // increment cp to length field

    if(type == EOL)
      break; // End of list

    if(cp >= buffer + length)
      break; // no length byte
    unsigned int optlen = *cp++;
    if(optlen & 0x80){
      // length is >= 128 bytes; fetch actual length from next N bytes, where N is low 7 bits of optlen
      int length_of_length = optlen & 0x7f;
      if(length_of_length > (int)sizeof(optlen) || cp + length_of_length > buffer + length)
        break; // length field is too long or runs past the packet
      optlen = 0;
      while(length_of_length > 0){
	optlen <<= 8;
	optlen |= *cp++;
	length_of_length--;
      }
    }
    if(cp + optlen >= buffer + length)
      break; // Invalid length
    switch(type){
    case EOL: // Shouldn't get here
      goto done;
    case GPS_TIME:
      *time = decode_int64(cp,optlen);
      break;
    case OUTPUT_SSRC: // Don't really need this, it's already been checked
      if((int32_t)decode_int32(cp,optlen) != ssrc)
	return -1; // Not what we want
      break;
    case DEMOD_TYPE:
      {
	const int i = decode_int(cp,optlen);
	if(i != SPECT_DEMOD)
	  return -1; // Not what we want
      }
      break;
    case RADIO_FREQUENCY:
      *freq = decode_double(cp,optlen);
      break;
#if 0  // Use this to fine-tweak freq later
    case FIRST_LO_FREQUENCY:
      l_lo1 = decode_double(cp,optlen);
      break;
    case SECOND_LO_FREQUENCY: // ditto
      l_lo2 = decode_double(cp,optlen);
      break;
#endif
    case BIN_DATA:
      l_count = optlen/sizeof(float);
      if(l_count > npower)
	return -2; // Not enough room in caller's array
      // Note these are still in FFT order
      for(int i=0; i < l_count; i++)
	power[i] = decode_float(cp + i * sizeof(float),sizeof(float)); // cp itself is advanced past the whole field below
      break;
    case RESOLUTION_BW:
      *rbw = decode_float(cp,optlen);
      break;
    case BIN_COUNT: // Do we check that this equals the length of the BIN_DATA tlv?
      l_ccount = decode_int(cp,optlen);
      break;
    case SPECTRUM_AVG:
      *avg = decode_int(cp,optlen);
      break;
    default:
      break;
    }
    cp += optlen;
  }
 done:
  ;
  if(l_ccount == 0 || l_count != l_ccount)
    return 0;
  return l_count;
}
