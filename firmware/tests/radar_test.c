/* gcc -O1 -g -fsanitize=address,undefined -I s3-main/main tests/radar_test.c s3-main/main/radar_core.c -o /tmp/rt && /tmp/rt
   A pretend LD2410B: answers byte by byte as in the maker's protocol document. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "radar_core.h"
static int64_t T; static uint8_t q[8192]; static int qh, qt;
static struct { bool conf, detail, fine, bt, pend_bt, pend_fine, dead, deaf, garble; int drop, down_until; uint8_t mg, sg, mv[9], st[9]; uint16_t es; bool p_fac; uint8_t minor; int64_t next, learn_at; uint8_t target; int cmds; bool stub; } S;
static void fac(void){ static const uint8_t m[9]={50,50,40,30,20,15,15,15,15}, s[9]={0,0,40,40,30,30,20,20,20}; memcpy(S.mv,m,9); memcpy(S.st,s,9); S.mg=S.sg=8; S.es=5; S.bt=1; S.fine=0; }
static void out(const void *p,int n){ for(int i=0;i<n;i++) q[qt++%8192]=((const uint8_t*)p)[i]; }
static void ack(uint8_t c,const uint8_t *d,int n){ uint8_t f[80]={0xFD,0xFC,0xFB,0xFA,(uint8_t)(n+2),0,c,1}; memcpy(f+8,d,n); memcpy(f+8+n,"\4\3\2\1",4); if(S.garble&&rand()%3==0) f[rand()%(12+n)]^=0x55; out(f,12+n); }
static void ok(uint8_t c){ uint8_t z[2]={0,0}; ack(c,z,2);} static void no(uint8_t c){ uint8_t z[2]={1,0}; ack(c,z,2);}
static uint32_t v32(const uint8_t*p){return p[0]|p[1]<<8|p[2]<<16|(uint32_t)p[3]<<24;}
static void reboot(void){ S.conf=S.detail=false; S.down_until=(int)T+900; if(S.p_fac){fac();S.p_fac=false;S.pend_bt=1;S.pend_fine=0;} S.bt=S.pend_bt; S.fine=S.pend_fine; qh=qt; }
static void wr(const uint8_t *b,int n){
  if(S.dead||T<S.down_until) return; if(S.drop>0){S.drop--;return;}
  if(n<12||memcmp(b,"\xFD\xFC\xFB\xFA",4)||memcmp(b+n-4,"\4\3\2\1",4)||(b[4]|b[5]<<8)!=n-10||b[7]){printf("BAD COMMAND FRAME\n");exit(1);}
  uint8_t c=b[6]; const uint8_t*v=b+8; int vn=n-12; S.cmds++;
  if(c==0xFF){ if(vn!=2||v[0]!=1)exit(2); S.conf=true; uint8_t d[6]={0,0,1,0,0x40,0}; ack(c,d,6); return; }
  if(!S.conf) { if(c==0xFE) ok(c); return; }
  switch(c){
  case 0xFE: S.conf=false; ok(c); break;
  case 0x62: S.detail=true; ok(c); break; case 0x63: S.detail=false; ok(c); break;
  case 0x60: if(vn!=18||v[0]!=0||v[6]!=1||v[12]!=2)exit(3); if(v32(v+2)<2||v32(v+2)>8||v32(v+8)<2||v32(v+8)>8){no(c);break;} if(!S.stub){S.mg=v32(v+2);S.sg=v32(v+8);S.es=v32(v+14);} ok(c); break;
  case 0x64: { if(vn!=18||v[0]!=0||v[6]!=1||v[12]!=2)exit(4); uint32_t g=v32(v+2); if(g>8||v32(v+8)>100||v32(v+14)>100){no(c);break;} S.mv[g]=v32(v+8); if(g>1)S.st[g]=v32(v+14); ok(c); break; }
  case 0x61: { uint8_t d[28]={0,0,0xAA,8,S.mg,S.sg}; memcpy(d+6,S.mv,9); memcpy(d+15,S.st,9); d[24]=S.es; d[25]=S.es>>8; ack(c,d,26); break; }
  case 0xA0: { uint8_t d[10]={0,0,0,0,S.minor,2,0x16,0x24,0x06,0x22}; ack(c,d,10); break; }
  case 0xAB: if(S.deaf) break; { uint8_t d[4]={0,0,S.fine,0}; ack(c,d,4); break; }
  case 0xAA: S.pend_fine=v[0]; ok(c); break;
  case 0xA5: { uint8_t on[8]={0,0,0x8F,0x27,0x2E,0xB8,0x0F,0x65}, of[8]={0,0,8,5,4,3,2,1}; ack(c,S.bt?on:of,8); break; }
  case 0xA4: S.pend_bt=v[0]; ok(c); break; case 0xA2: S.p_fac=true; ok(c); break; case 0xA3: ok(c); reboot(); break;
  case 0x0B: S.learn_at=T+20000; ok(c); break; case 0x1B: { uint8_t d[4]={0,0,(uint8_t)(!S.learn_at?0:T<S.learn_at?1:2),0}; ack(c,d,4); break; }
  default: printf("unknown command %02x\n",c); exit(5); } }
static void tick(void){ if(S.dead||S.conf||T<S.down_until||T<S.next) return; S.next=T+100;
  uint8_t st=S.learn_at&&T<S.learn_at?4:S.target;
  if(S.detail){ uint8_t f[45]={0xF4,0xF3,0xF2,0xF1,0x23,0,1,0xAA,st,0x1E,0,0x3C,0x2C,1,0x39,0,0,8,8}; for(int i=0;i<9;i++){f[19+i]=60-i;f[28+i]=30-i;} f[39]=0x55; memcpy(f+41,"\xF8\xF7\xF6\xF5",4); out(f,45); }
  else { uint8_t f[23]={0xF4,0xF3,0xF2,0xF1,0x0D,0,2,0xAA,st,0x51,0,0,0,0,0x3B,0,0,0x55,0,0xF8,0xF7,0xF6,0xF5}; out(f,23);} }
static int rd(uint8_t*b,int max,int ms){ int n=0; for(int64_t e=T+ms;;){ tick(); while(qh<qt&&n<max) b[n++]=q[qh++%8192]; if(n==max||T>=e) return n; T++; } }
static int64_t now(void){return T;}
static int bad;
#define CK(c) do{ if(!(c)){ printf("FAIL line %d: %s\n",__LINE__,#c); bad++; } }while(0)
static rc_t R;
static void fresh(uint8_t minor){ memset(&S,0,sizeof S); memset(&R,0,sizeof R); qh=qt=0; T=1000; fac(); S.pend_bt=1; S.minor=minor; R.read=rd; R.write=wr; R.now=now; R.cfg.fine=R.cfg.bt=-1; }
int main(void){
  fresh(0x44); S.target=1; for(int i=0;i<5;i++) rc_pump(&R,200);
  CK(R.frames>=9&&!R.bad&&R.target==1&&R.move_cm==0x51&&!R.live&&S.cmds==0);
  rc_want_t w={.what=RC_READ}; CK(!rc_apply(&R,&w)); CK(R.cfg.known&&R.cfg.empty_s==5&&R.cfg.move_gate==8&&R.cfg.move[2]==40&&R.cfg.still[8]==20&&R.cfg.fine==0&&R.cfg.bt==1&&R.cfg.major==2&&R.cfg.minor==0x44&&R.cfg.build==0x22062416); CK(!S.conf);
  CK(rc_detail(&R,true)); for(int i=0;i<3;i++) rc_pump(&R,200); CK(R.live&&R.lm[0]==60&&R.lm[8]==52&&R.ls[8]==22&&R.still_cm==300&&R.still_e==0x39);
  CK(rc_detail(&R,false)); rc_pump(&R,300); CK(!R.live&&!S.detail);
  w=(rc_want_t){.what=RC_GATE,.move_gate=4,.still_gate=3,.empty_s=600}; CK(!rc_apply(&R,&w)); CK(S.mg==4&&S.sg==3&&S.es==600&&R.cfg.empty_s==600&&!S.conf);
  w=(rc_want_t){.what=RC_SENS,.sens_mask=1<<3|1<<0}; w.move[3]=77;w.still[3]=66;w.move[0]=11;w.still[0]=0; CK(!rc_apply(&R,&w)); CK(S.mv[3]==77&&S.st[3]==66&&S.mv[0]==11&&S.mv[4]==20&&S.st[4]==30);
  w=(rc_want_t){.what=RC_STEP,.fine=true}; CK(!rc_apply(&R,&w)); CK(S.fine&&R.cfg.fine==1);
  w=(rc_want_t){.what=RC_BT,.bt=false}; CK(!rc_apply(&R,&w)); CK(!S.bt&&R.cfg.bt==0&&S.fine);
  w=(rc_want_t){.what=RC_FACTORY}; CK(!rc_apply(&R,&w)); CK(S.mg==8&&S.es==5&&S.bt&&!S.fine&&S.mv[3]==30&&R.cfg.bt==1);
  /* learning the empty room */
  w=(rc_want_t){.what=RC_LEARN}; CK(!rc_apply(&R,&w)); CK(!S.conf); S.target=0; rc_pump(&R,300); CK(R.learn==4); CK(rc_learn_poll(&R)==1); T+=21000; CK(rc_learn_poll(&R)==2); rc_pump(&R,300); CK(R.target==0);
  /* older sensor: no fine steps, cannot learn */
  fresh(0x02); S.deaf=true; w=(rc_want_t){.what=RC_READ}; CK(!rc_apply(&R,&w)); CK(R.cfg.known&&R.cfg.fine==-1); w.what=RC_LEARN; CK(rc_apply(&R,&w)!=NULL&&!S.conf&&!S.learn_at);
  /* lost commands are repeated */
  fresh(0x44); S.drop=2; w=(rc_want_t){.what=RC_GATE,.move_gate=5,.still_gate=5,.empty_s=30}; CK(!rc_apply(&R,&w)); CK(S.mg==5&&S.es==30);
  /* it says yes but does not keep it */
  fresh(0x44); S.stub=true; const char *e=rc_apply(&R,&w); CK(e&&strstr(e,"did not take")); CK(!S.conf);
  /* nobody there */
  fresh(0x44); S.dead=true; int64_t t0=T; e=rc_apply(&R,&w); CK(e&&strstr(e,"does not answer")); CK(T-t0<1500); CK(!rc_detail(&R,true));
  /* damaged bytes: never crash, never a wrong success */
  int good=0,wrong=0; for(int k=0;k<3000;k++){ srand(k); fresh(0x44); S.garble=true; w=(rc_want_t){.what=RC_SENS|(k&1?RC_GATE:0),.move_gate=2+k%7,.still_gate=2+k%5,.empty_s=(uint16_t)(1+k),.sens_mask=(uint16_t)(k&511)}; for(int g=0;g<9;g++){w.move[g]=(k+g)%101;w.still[g]=g>1?(k*3+g)%101:0;}
    if(!rc_apply(&R,&w)){ good++; if(k&1&&(S.mg!=w.move_gate||S.es!=w.empty_s)) wrong++; for(int g=0;g<9;g++) if(k>>g&1&&S.mv[g]!=w.move[g]) wrong++; } }
  printf("damaged line: %d of 3000 saved, %d wrongly reported\n",good,wrong); CK(!wrong);
  /* pure noise as input */
  fresh(0x44); S.dead=true; for(int k=0;k<200000;k++){ uint8_t b=rand(); static const uint8_t h[]={0xF4,0xF3,0xF2,0xF1,0xFD,0xFC,0xFB,0xFA}; if(rand()%3) b=h[rand()%8]; out(&b,1); if(k%40==0) rc_pump(&R,1); }
  puts(bad?"FAILED":"all passed"); return bad!=0; }
