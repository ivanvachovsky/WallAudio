// ww_host model.tflite window mode file.wav...   mode: raw, or a level in dB: speech is turned down to that peak and goes through micdsp, as on the box
#include "ww_core.h"
extern "C" {
#include "micdsp.h"
}
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
static std::vector<uint8_t> rd(const char*p){std::vector<uint8_t> b;FILE*f=fopen(p,"rb");if(!f){perror(p);exit(1);}uint8_t t[4096];size_t n;while((n=fread(t,1,4096,f))>0)b.insert(b.end(),t,t+n);fclose(f);return b;}
int main(int c,char**v){
  auto m=rd(v[1]);alignas(16) static uint8_t arena[120000];const char*e=nullptr;uint8_t*mm=(uint8_t*)aligned_alloc(16,(m.size()+15)&~15);memcpy(mm,m.data(),m.size());
  ww_t*w=ww_open(mm,m.size(),atoi(v[2]),arena,sizeof arena,&e);if(!w){printf("cannot open: %s\n",e);return 2;}
  printf("arena %zu bytes\n",ww_arena_used(w));bool raw=!strcmp(v[3],"raw");
  for(int a=4;a<c;a++){auto b=rd(v[a]);size_t o=12;while(o+8<b.size()&&memcmp(&b[o],"data",4))o+=8+*(uint32_t*)&b[o+4];o+=8;std::vector<int16_t> s(24000,0);s.insert(s.end(),(int16_t*)&b[o],(int16_t*)&b[0]+b.size()/2);s.resize(s.size()+12000,0);s.resize(s.size()/160*160);
    if(!raw){float pk=1;for(auto x:s)pk=fmaxf(pk,abs(x));float g=powf(10,atof(v[3])/20)*32767/pk;srand(1);micdsp_t d;micdsp_init(&d);for(size_t i=0;i<s.size();i+=160){int16_t lr[320],mo[160];for(int k=0;k<160;k++){float n=powf(10,-72/20.f)*32767*((rand()+(float)rand())/RAND_MAX-1);lr[2*k]=lr[2*k+1]=lrintf(s[i+k]*g+n);}if(getenv("FIX")){float fg=powf(10,atof(getenv("FIX"))/20);for(int k=0;k<160;k++){float y=lr[2*k]*fg;mo[k]=y>32767?32767:y<-32768?-32768:y;}}else micdsp_run(&d,lr,mo,160);memcpy(&s[i],mo,320);}}
    ww_reset(w);float mx=0;size_t at=0;for(size_t i=0;i<s.size();i+=160){float p=ww_feed(w,&s[i]);if(p>mx){mx=p;at=i;}}
    const char*n=strrchr(v[a],'/');n=n?n+1:v[a];printf("%-28s max %.3f at %.2f s\n",strstr(v[a],"tests/")?strstr(v[a],"tests/")+6:n,mx,at/16000.-1.5);}
  ww_close(w);}
