/* gcc -O2 -I../s3-main/main light_test.c ../s3-main/main/lightshow.c -lm && ./a.out < song_levels.txt   (one dB value per 100 ms) */
#include "lightshow.h"
#include <stdio.h>
#include <math.h>
static uint8_t o[20][3];
static void show(const char*t){printf("%-34s",t);for(int i=0;i<20;i++){int r=o[i][0],g=o[i][1],b=o[i][2];putchar(r+g+b<60?'.':b>100?'B':r>50&&g<20?'R':r>50?'A':'G');}puts("");}
static void hold(int st,float l,float r,float bl,float br,const char*t){light_t s={0};for(int f=0;f<200;f++)light_frame(&s,st,l,r,bl,br,0.025f,o,20);show(t);}
int main(void){
  hold(1,-16,-16,1,1,"bar, 0 VU");hold(1,-19,-16,.5,1,"bar ignores balance");
  hold(2,-16,-16,1,1,"centre, equal at 0 VU");hold(2,-13,-13,1,1,"centre, equal at +3");hold(2,-16,-28,1,1,"centre, right side quiet");
  hold(2,-16,-16,.5,1,"centre, slider 50 to the right");hold(2,-16,-16,1,0,"centre, slider full left");
  light_t s={0};float db;int n=0;float mn=9,mx=0;double hmin=9,hmax=0;int thr[4]={12,62,37,87};
  while(scanf("%f",&db)==1)for(int f=0;f<4;f++){light_frame(&s,3,db,db,1,1,0.025f,o,20);n++;if(n<80)continue;
    double R=0,G=0;for(int i=0;i<20;i++){R+=(o[i][0]*15+thr[i&3])/100;G+=(o[i][1]*15+thr[i&3])/100;}
    if(G/R<hmin) hmin=G/R;if(G/R>hmax)hmax=G/R;if(s.glow<mn)mn=s.glow;if(s.glow>mx)mx=s.glow;
    if(n%80==0){printf("glow %4.1f s: %.2f |",n*.025,s.glow);for(int k=0;k<s.glow*40;k++)putchar('#');printf("  LED values at 15%%: red %.1f green %.1f\n",R/20,G/20);}}
  printf("glow %.2f..%.2f, green/red %.3f..%.3f (wanted %.3f)\n",mn,mx,hmin,hmax,88/255.);
  int f=0;while(light_frame(&s,3,-120,-120,1,1,0.025f,o,20))f++;printf("fades to dark in %.1f s\n",f*.025);
}
