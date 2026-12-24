"""Compiles on_key(), style_pick() and follow_room() out of main.c, and the key reader out of keys.c, with a simulated clock and finger. python3 keys_test.py"""
import re, subprocess, pathlib
m = pathlib.Path('../s3-main/main/main.c').read_text(); k = pathlib.Path('../s3-main/main/keys.c').read_text()
a = m[m.index('#define BAR_US'):m.index('/* ---------------- LED user interface')]
f = m[m.index('static volatile uint8_t s_led_pct'):m.index('static void ui_task(void *arg)')]
kt = k[k.index('#define POLL_MS'):k.index('static void keys_gpio')]
c = r'''
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <setjmp.h>
#include <string.h>
typedef enum { KEY_UP_TAP, KEY_DN_TAP, KEY_UP_HOLD, KEY_DN_HOLD, KEY_BOTH_TAP, KEY_BOTH_HOLD, KEY_UP_REPEAT, KEY_DN_REPEAT } key_event_t;
typedef void (*key_cb_t)(key_event_t);
typedef struct { bool lux_ok; float lux; } sensors_t;
enum { ZC_LIGHT_NORMAL, ZC_LIGHT_PULSE_BAR, ZC_LIGHT_PULSE_CENTRE, ZC_LIGHT_PULSE_GLOW, ZC_LIGHT_EQ };
#define ESP_LOGI(...) 
#define ZL_CMD_PAUSE 0
#define PIN_BTN_UP 0
#define PIN_BTN_DN 1
#define pdMS_TO_TICKS(x) (x)
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x)
#define portEXIT_CRITICAL(x)
static int64_t T = 1000000; static int64_t esp_timer_get_time(void) { return T; }
static bool room, muted, mic, pairing; static int vol = 40, saved = -1; static float led;
static bool amp_requested(void){return room;} static void amp_request(bool o){room=o;} static int audio_get_volume(void){return vol;}
static void audio_set_volume(int v){vol=v<0?0:v>100?100:v;} static void audio_set_mute(bool x){muted=x;} static bool audio_get_mute(void){return muted;}
static void btlink_set_volume(uint8_t v){} static void net_volume_changed(void){} static void btlink_pair(int s){pairing=true;} static void btlink_cmd(int c){} static void zc_radio_stop(void){}
static void mic_power(bool o){mic=o;} static bool mic_is_on(void){return mic;} static void voice_stop(void){} static void net_save_mic(void){} static void net_eq_step(int d){} static void zc_notify(void){}
static void net_save_light_style(uint8_t s){saved=s;} static void ui_set_light_style(uint8_t s); static void leds_set_brightness(float p){led=p;}
''' + a + r'''
static void ui_set_light_style(uint8_t s){s_light_style=s;}
''' + f + r'''
/* the finger: list of (down ms, up ms, keys) */
static struct { int d, u, k; } F[16]; static int nF; static int64_t t0; static int endms; static jmp_buf J;
static int gpio_get_level(int pin){ int ms=(T-t0)/1000; for(int i=0;i<nF;i++) if((F[i].k>>pin&1)&&ms>=F[i].d&&ms<F[i].u) return 0; return 1; }
static void vTaskDelay(int ms){ T+=ms*1000; if((T/1000)%50<10) vol_watch(room);   /* the light task, 20 times a second */ if((T-t0)/1000>=endms) longjmp(J,1); }
''' + kt + r'''
static void run(int ms){ s_cb=on_key; t0=T; endms=ms; if(!setjmp(J)) keys_task(NULL); }
#define P(...) do{ int q[][3]={__VA_ARGS__}; nF=sizeof(q)/sizeof(q[0]); for(int i=0;i<nF;i++){F[i].d=q[i][0];F[i].u=q[i][1];F[i].k=q[i][2];} }while(0)
static int bad; static void chk(const char*n,bool ok){ printf("%s %s  [room %d vol %d style %d bar %d]\n",ok?"PASS":"FAIL",n,room,vol,s_light_style,T<s_bar_until+FADE_US); bad+=!ok; }
static bool bar(void){return T<s_bar_until+FADE_US;}
int main(void){
 P({200,300,1}); run(600); chk("off: + click only switches on",room&&vol==40&&bar());
 P({200,2500,3}); run(3000); chk("both held: off",!room&&!bar());
 P({200,300,2}); run(600); chk("off: - click only switches on",room&&vol==40);
 T+=20000000; P({200,300,1}); run(1000); chk("first click shows, no change",vol==40&&bar());
 P({200,300,1},{900,1000,1}); run(1500); chk("next two clicks +10",vol==50&&s_light_style==0);
 P({200,300,2}); run(9000); chk("- lowers, bar still there after 8.7 s",vol==45&&bar());
 T+=4000000; chk("bar gone after 10 s and the fade",!bar());
 for(int i=1;i<=5;i++){ P({200,290,1},{420,510,1}); run(1500); char b[60]; sprintf(b,"double click %d: next style",i); chk(b,s_light_style==(i-1)%4+1&&vol==45&&!bar()); }
 P({200,290,2},{420,510,2}); run(1500); chk("double click -: dark",s_light_style==0&&saved==0&&vol==45);
 /* the case of Dec 24: double clicks while the bar is showing */
 P({200,300,1}); run(1500); chk("bar showing",bar()&&vol==45);
 for(int i=1;i<=6;i++){ if(i%2) {P({200,300,1}); run(1200);} int v0=vol; P({200,290,1},{450,540,1}); run(1500); char b[70]; sprintf(b,"double click %d with the bar: style seen, volume kept",i); chk(b,s_light_style==(i-1)%4+1&&vol==v0&&!bar()); }
 P({200,300,1}); run(1500); { int v0=vol; P({200,290,1},{450,540,1},{700,790,1},{950,1040,1}); run(2000); chk("even clicks with the bar: +20",vol==v0+20&&s_light_style==2); }
 /* his own clicks, from the box's record of Dec 24, 10:05 (release times) */
 /* 0.14.2, Dec 24 10:23: style changed eight times, he saw only the volume bar */
 T+=20000000; ui_set_light_style(2); { int v0=vol; P({0,96,1},{1360,1456,1},{1590,1687,1},{3500,3599,1},{3720,3820,1},{6560,6662,1},{6860,6958,1}); run(8500); chk("his clicks at 10:23: three styles on, all seen",s_light_style==1&&!bar()&&vol==v0); }
 T+=20000000; ui_set_light_style(1); { int v0=vol; P({150,238,2},{600,691,2}); run(1200); chk("his pair, 453 ms: dark at once",s_light_style==0&&vol==v0&&!bar()); }
 T+=20000000; { int v0=vol; ui_set_light_style(1); P({200,290,1},{640,730,1},{1290,1380,1},{1700,1790,1}); run(2200); chk("two pairs 650 ms apart: two styles on",s_light_style==3&&vol==v0); }
 T+=20000000; { int v0=vol; P({200,290,1},{410,500,1},{730,820,1}); run(2000); chk("three quick +, no bar: +10, style as before",s_light_style==3&&vol==v0+10); } ui_set_light_style(2);
 T+=20000000; { int v0=vol; P({200,290,2},{450,540,2},{700,790,2}); run(2000); chk("three quick - without the bar: shows, then -10",vol==v0-10&&s_light_style==2); }
 P({200,290,2},{450,540,2}); { int v0=vol; run(1500); chk("double - with the bar: dark, volume kept",vol==v0&&s_light_style==0); } vol=45; P({0,0,0}); run(300); T+=20000000;
 T+=20000000; P({200,290,1},{1100,1200,1}); run(2000); chk("slow second click is volume",s_light_style==0&&vol==50);
 T+=20000000; P({200,2500,1}); run(3000); chk("+ held: pairing",pairing&&vol==50);
 P({200,2500,2}); run(3000); chk("- held: mics",mic&&vol==50);
 P({0,5000,3}); run(6000); chk("keys down from power-up are ignored",room&&vol==50);
 T+=20000000; muted=true; P({200,300,1}); run(1000); bool m1=muted; P({200,300,1}); run(1000); chk("muted: first click shows, second sounds",m1&&!muted&&vol==55);
 /* brightness, with the lights shining on the sensor */
 float amb[]={0,1,5,13,30,90,300,2000},last=0; ui_set_brightness(15);
 for(int i=0;i<8;i++){ float mn=1e9,mx=0; for(int n=0;n<2000;n++){ static float lx; if(n%20==0) lx=amb[i]+0.28f*led; sensors_t s={true,lx}; follow_room(&s,true,0.05f); if(n>1000){mn=fminf(mn,led);mx=fmaxf(mx,led);} }
  printf("  %6.0f lx -> %.1f %%\n",amb[i],led); chk("steady and brighter than in less light",mx-mn<0.3f&&led>last); last=led; }
 return bad; }
'''
pathlib.Path('/tmp/keys_t.c').write_text(c)
r = subprocess.run('gcc -O1 -w -o /tmp/keys_t /tmp/keys_t.c -lm && /tmp/keys_t', shell=True); raise SystemExit(r.returncode)
