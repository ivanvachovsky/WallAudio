/* gcc -O2 -I../s3-main/main micdsp_test.c ../s3-main/main/micdsp.c -lm && ./a.out */
#include "micdsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
static float run(float db,float f,int secs,float noise_db,float*pkout){micdsp_t s;micdsp_init(&s);int16_t in[320],o[160];double e=0;long n=0;float pk=0;int t=0;
 for(int b=0;b<secs*100;b++){for(int i=0;i<160;i++,t++){float syl=fmodf(t/16000.f,0.4f)<0.25f?1:0;float v=syl*powf(10,db/20)*sinf(2*M_PI*f*t/16000)+powf(10,noise_db/20)*((rand()/(float)RAND_MAX)*2-1);in[2*i]=in[2*i+1]=lrintf(v*32767);}
  micdsp_run(&s,in,o,160);if(b>=secs*50)for(int i=0;i<160;i++){float a=abs(o[i])/32768.f;if(a>pk)pk=a;e+=a*a;n++;}}
 *pkout=20*log10f(pk+1e-9);return 10*log10(e/n+1e-12);}
int main(){float p;for(int d=-15;d>=-75;d-=10){float r=run(d,500,6,-80,&p);printf("voice peak %4d dB -> out peak %.1f rms %.1f\n",d,p,r);}
 float r=run(-200,500,6,-70,&p);printf("empty room noise -70 -> peak %.1f\n",p);r=run(-30,40,6,-90,&p);printf("40 Hz rumble at -30 -> peak %.1f (100 Hz+ would be -12)\n",p);(void)r;}
