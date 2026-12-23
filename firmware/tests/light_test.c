/* gcc -O2 -I../s3-main/main light_test.c ../s3-main/main/lightshow.c -lm && ./a.out < levels.txt   (one dB value per 100 ms) */
#include "lightshow.h"
#include <stdio.h>
#include <math.h>
int main(void){
  uint8_t o[20][3];
  for(int vu=-20;vu<=6;vu+=(vu<-6?7:1)){light_t s={0};for(int f=0;f<200;f++)light_frame(&s,1,VU_REF_DB+vu,0.025f,o,20);
    printf("%4d VU ",vu);for(int i=0;i<20;i++)putchar(o[i][0]+o[i][1]<60?'.':o[i][0]>50&&o[i][1]<20?'R':o[i][0]>50?'A':'G');printf("  needle %.2f\n",s.x);}
  light_t s={0};float db;int n=0,red=0,a=0;float mx=0,sum=0;
  /* the page's own formula beside it */
  double jx=0,jv=0,err=0;
  while(scanf("%f",&db)==1){for(int f=0;f<4;f++){light_frame(&s,1,db,0.025f,o,20);
      double t=fmin(1.06,pow(10,(db+16)/20)/pow(10,3/20.0)),wn=2*M_PI*2.1,h=0.025/4;for(int k=0;k<4;k++){jv+=(wn*wn*(t-jx)-2*.78*wn*jv)*h;jx+=jv*h;if(jx>1.06){jx=1.06;if(jv>0)jv=0;}if(jx<-.03){jx=-.03;if(jv<0)jv=0;}}
      double e=fabs(jx-s.x);if(e>err)err=e;
      n++;if(s.x>0.708)red++;if(s.x>0.56)a++;if(s.x>mx)mx=s.x;sum+=s.x;}}
  if(n)printf("music %.0f s: mean needle %.2f, max %.2f, over 0 VU %.1f%%, biggest difference from the page's needle %.5f\n",n*.025,sum/n,mx,100.0*red/n,err);
}
