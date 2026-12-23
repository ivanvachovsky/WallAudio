"""Runs voice_host (the box's voice code on this computer) against aioesphomeapi, the library Home Assistant itself uses,
   driven the way Home Assistant's esphome/assist_satellite.py drives it.   python3 voice_test.py /path/to/voice_host"""
import asyncio, sys, socket, random, struct, math
from aioesphomeapi import APIClient, VoiceAssistantEventType as E
PORT=16053; fails=0
def check(n,ok,extra=''):
    global fails; print(('ok   ' if ok else 'FAIL '),n,extra); fails+=not ok
class Box:
    async def start(s):
        s.p=await asyncio.create_subprocess_exec(sys.argv[1],str(PORT),stdin=-1,stdout=-1,stderr=-1); s.lines=[]; s.ev=asyncio.Event(); asyncio.create_task(s.rd()); await s.until('UP')
    async def rd(s):
        while (l:=await s.p.stdout.readline()): s.lines.append(l.decode(errors='strict').rstrip()); s.ev.set()
    async def until(s,t,timeout=6,start=0):
        try:
            async with asyncio.timeout(timeout):
                while True:
                    for l in s.lines[start:]:
                        if t in l: return l
                    s.ev.clear(); await s.ev.wait()
        except TimeoutError: return ''
    def send(s,c): s.p.stdin.write(c.encode())
class Hub:
    def __init__(s): s.audio=[]; s.starts=0; s.stops=[]; s.done=0
    async def connect(s,psk=None):
        s.c=APIClient('127.0.0.1',PORT,None,client_info='Home Assistant 2026.2',noise_psk=psk); await s.c.connect(login=True)
        s.info=await s.c.device_info(); s.ents=await s.c.list_entities_services()
        s.unsub=s.c.subscribe_voice_assistant(handle_start=s.st,handle_stop=s.sp,handle_audio=s.au,handle_announcement_finished=s.fin); await asyncio.sleep(.1)
    async def st(s,cid,flags,aset,ww): s.starts+=1; s.ww=ww; s.flags=flags; s.audio=[]; return 0
    async def sp(s,abort): s.stops.append(abort)
    async def au(s,d,*a): s.audio.append(d)
    async def fin(s,m): s.done+=1
    def e(s,t,d={}): s.c.send_voice_assistant_event(t,d)
    async def answer(s,pcm):
        s.e(E.VOICE_ASSISTANT_TTS_STREAM_START)
        for i in range(0,len(pcm),1024): s.c.send_voice_assistant_audio(pcm[i:i+1024]); await asyncio.sleep(len(pcm[i:i+1024])/32000*.9)
        s.e(E.VOICE_ASSISTANT_TTS_STREAM_END)
def psum(b):
    x=0
    for (v,) in struct.iter_unpack('<H',b): x=(x*31+v)&0xffffffff
    return x
async def main():
    b=Box(); await b.start(); h=Hub()
    b.send('t'); check('talk without a Hub', 'not connected' in await b.until('STATE error'))
    await h.connect()
    i=h.info; check('device info',i.name=='zumungo-streamer-5f09' and i.mac_address=='84:C7:BB:6A:5F:08' and i.friendly_name=='Zumungo Streamer 5F09',f'{i.manufacturer} | {i.model} | {i.project_name} {i.project_version}')
    f=i.voice_assistant_feature_flags_compat(h.c.api_version); check('voice features',f==7,f'{f} api {h.c.api_version}')
    # full conversation
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); await asyncio.sleep(2)
    a=b''.join(h.audio); check('microphone sound arrives',h.starts==1 and h.flags==0 and 1.6<len(a)/32000<2.3,f'{len(a)/32000:.2f} s, whole and in order: {all(abs(v-int(8000*math.sin(2*math.pi*440*k/16000)))<=1 for k,(v,) in enumerate(struct.iter_unpack("<h",a)))}')
    h.e(E.VOICE_ASSISTANT_RUN_START); h.e(E.VOICE_ASSISTANT_STT_START); h.e(E.VOICE_ASSISTANT_STT_VAD_START); h.e(E.VOICE_ASSISTANT_STT_VAD_END,{}); 
    check('stops listening at the end of speech',bool(await b.until('MIC 0',start=n)) and bool(await b.until('STATE thinking',start=n)))
    k=len(h.audio); await asyncio.sleep(.3); check('no sound sent after that',len(h.audio)==k)
    h.e(E.VOICE_ASSISTANT_STT_END,{'text':'What time is it?'}); h.e(E.VOICE_ASSISTANT_INTENT_START); h.e(E.VOICE_ASSISTANT_INTENT_END,{'conversation_id':'01ABC','continue_conversation':'0'})
    h.e(E.VOICE_ASSISTANT_TTS_START,{'text':'It is 12:40.'}); h.e(E.VOICE_ASSISTANT_TTS_END,{'url':'http://x/y.wav'}); h.e(E.VOICE_ASSISTANT_RUN_END)
    pcm=bytes(random.randrange(256) for _ in range(48000)); await h.answer(pcm)
    l=await b.until('STATE idle',start=n); check('answer whole, texts right',f'said={len(pcm)//2} sum={psum(pcm)} ' in l and '[What time is it?]' in l and '[It is 12:40.]' in l,l)
    await asyncio.sleep(.2); check('Hub told the answer was heard',h.done==1)
    # server errors
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); h.e(E.VOICE_ASSISTANT_ERROR,{'code':'stt-no-text-recognized','message':'No text recognized'}); check('nothing understood','No words' in await b.until('STATE error',start=n)); 
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); h.e(E.VOICE_ASSISTANT_ERROR,{'code':'x','message':'é'*400}); l=await b.until('STATE error',start=n); check('long accented message kept readable','The Hub says: éé' in l and b.p.returncode is None)
    # no spoken answer
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); h.e(E.VOICE_ASSISTANT_STT_END,{'text':'x'}); h.e(E.VOICE_ASSISTANT_RUN_END); check('ends without an answer',bool(await b.until('STATE idle',start=n)))
    # stop while speaking, then talk again while speaking
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); h.e(E.VOICE_ASSISTANT_STT_END,{'text':'x'}); t=asyncio.create_task(h.answer(pcm*3)); await b.until('STATE speaking',start=n); await asyncio.sleep(.5); b.send('s'); check('stop while it speaks',bool(await b.until('STATE idle',2,start=n))); await t; await asyncio.sleep(.2); check('late sound ignored',not [x for x in b.lines[n:] if 'STATE speaking' in x][1:])
    n=len(b.lines); b.send('t'); check('talk again right after',bool(await b.until('STATE listening',start=n)) and h.starts==6,str(h.starts)); b.send('s'); await b.until('STATE idle',start=n)
    # started by the wake word; another satellite was faster
    n=len(b.lines); b.send('w'); await b.until('STATE listening',start=n); await asyncio.sleep(.2); check('wake word named to the Hub',h.ww=='Hey Zumungo' and h.flags==0,repr(h.ww)); h.e(E.VOICE_ASSISTANT_ERROR,{'code':'duplicate_wake_up_detected','message':'x'})
    check('gives way to another satellite',bool(await b.until('STATE idle',start=n)) and not [x for x in b.lines[n:] if 'STATE error' in x])
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); await asyncio.sleep(.2); check('Talk button names no wake word',not h.ww,repr(h.ww)); b.send('s'); await b.until('STATE idle',start=n)
    # lost connection while listening
    n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); await h.c.disconnect(force=True); check('Hub lost while listening','Lost the connection' in await b.until('STATE error',start=n) and any('MIC 0' in x for x in b.lines[n:]))
    # encryption key set by mistake, then plain again; second server takes over
    try: await Hub().connect('QRTIErOb/fcE9Ukd/5qA3RGYMn0Y+p06U58SCtOXvPc='); check('encrypted client refused',False)
    except Exception as e: check('encrypted client refused cleanly',True,type(e).__name__)
    h1,h2=Hub(),Hub(); await h1.connect(); await h2.connect(); n=len(b.lines); b.send('t'); await b.until('STATE listening',start=n); await asyncio.sleep(.4); check('newest server gets the voice',h2.starts==1 and h1.starts==0); b.send('s'); await b.until('STATE idle',start=n)
    # rubbish and split messages
    for k in range(300):
        s=socket.create_connection(('127.0.0.1',PORT)); r=random.random(); d=random.randbytes(random.randrange(1,3000))
        if r<.7: body=random.randbytes(random.randrange(0,120)); d=b'\0'+bytes([len(body)])+bytes([random.choice([1,3,7,9,11,89,91,92,106,119,121,124])])+body
        try: s.sendall(d)
        except OSError: pass
        s.close()
        if k%20==0: await asyncio.sleep(.02)
    await asyncio.sleep(1.2); check('300 rubbish connections survived',b.p.returncode is None)
    s=socket.create_connection(('127.0.0.1',PORT)); s.settimeout(1)
    for ch in b'\0\0\7\0\0\7': s.sendall(bytes([ch])); await asyncio.sleep(.03)
    await asyncio.sleep(.2); check('split messages',s.recv(99)==b'\0\0\x08\0\0\x08'); s.close()
    h=Hub(); await h.connect(); check('Hub connects again after all that',h.info.name.startswith('zumungo'))
    await h.c.disconnect(); b.send('q'); await asyncio.sleep(.3); err=(await b.p.stderr.read()).decode(); check('no memory errors',not err,err[:1500])
    print('FAILED' if fails else 'ALL PASSED',fails)
asyncio.run(main())
