/* gcc -O1 -g -fsanitize=address -I../s3-main/main voice_host.c ../s3-main/main/voice_core.c -lpthread -o voice_host   ./voice_host PORT
   stdin: t = talk, s = stop. The microphone is a 440 Hz tone; the answer is counted. See voice_test.py */
#include "voice_core.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
static int64_t ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000LL+t.tv_nsec/1000000;}
static void lg(const char*l){printf("LOG %s\n",l);fflush(stdout);}
static int64_t m0;static long mread;static bool mon;
static void mic(bool on){mon=on;m0=ms();mread=0;printf("MIC %d\n",on);fflush(stdout);}
static int mr(int16_t*o,int max){long have=(ms()-m0)*16-mread;if(!mon||have<max)return 0;for(int i=0;i<max;i++)o[i]=8000*sin(2*M_PI*440*(mread+i)/16000.);mread+=max;return max;}
static int64_t play_end;static long said;static uint32_t sum;
static void say(const int16_t*p,int n){int64_t t=ms();if(play_end<t)play_end=t+200;play_end+=n/16;said+=n;for(int i=0;i<n;i++)sum=sum*31+(uint16_t)p[i];}
static int left(void){int64_t d=play_end-ms();return d>0?d*16:0;}
static void st(void){play_end=0;}
static void state(vc_state_t s){static const char*n[]={"idle","listening","thinking","speaking","error"};vc_status_t v;vc_get(&v);printf("STATE %s said=%ld sum=%u heard=[%s] answer=[%s] error=[%s]\n",n[s],said,sum,v.heard,v.answer,v.error);fflush(stdout);if(s==VC_IDLE||s==VC_ERROR){said=0;sum=0;}}
int main(int c,char**v){vc_platform_t p={.name="zumungo-streamer-5f09",.friendly="Zumungo Streamer 5F09",.mac="84:C7:BB:6A:5F:08",.version="0.12.0",.product="Streamer-Amp Rev C",.now_ms=ms,.log=lg,.mic=mic,.mic_read=mr,.say=say,.say_left=left,.say_stop=st,.state=state};
 if(!vc_start(&p,atoi(v[1])))return 1;fcntl(0,F_SETFL,O_NONBLOCK);puts("UP");fflush(stdout);
 for(;;){vc_loop(50);char b;while(read(0,&b,1)==1){if(b=='t')vc_talk();if(b=='w')vc_wake("Hey Zumungo");if(b=='s')vc_stop();if(b=='q')return 0;}}}
