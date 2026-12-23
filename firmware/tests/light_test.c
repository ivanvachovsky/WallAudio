/* gcc -O2 -I../s3-main/main light_test.c ../s3-main/main/lightshow.c -lm && ./a.out */
#include "lightshow.h"
#include <stdio.h>
#include <math.h>
int main(void){
  for(int loud=0;loud<2;loud++)for(int st=1;st<=3;st++){light_t s={0};uint8_t o[20][3];s.ref_db=-120;float mn=9e9,mx=0,sum=0;int c=0;
    for(int f=0;f<400;f++){float t=f*0.025f,b=fmodf(t,0.5f);float db=(loud?-12:-38)-18*(1-expf(-b/0.15f));
      light_frame(&s,st,db,0.025f,o,20);float lit=0;for(int i=0;i<20;i++)lit+=(o[i][0]+o[i][1]+o[i][2])/255.f;
      if(f>=200){if(lit<mn)mn=lit;if(lit>mx)mx=lit;sum+=lit;c++;}
      if(st<3&&loud&&f>=200&&f<220&&f%4==0){printf("  ");for(int i=0;i<20;i++)putchar(o[i][0]+o[i][1]+o[i][2]>40?(o[i][0]>200&&o[i][1]<40?'R':o[i][0]>100?'A':o[i][2]>100?'B':'G'):'.');puts("");}}
    int f=0;while(light_frame(&s,st,-120,0.025f,o,20)&&f<1000)f++;
    printf("%s style %d: light %.1f..%.1f mean %.1f, dark %.1f s after the music\n",loud?"loud ":"quiet",st,mn,mx,sum/c,f*0.025);}
}
