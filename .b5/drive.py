#!/usr/bin/env python3
# [PROFILE=dir] drive.py URL OUT.png: Chrome by its driver, with real frames: waits until the title does not end with "...", prints it, writes the picture.
import base64, json, os, subprocess, sys, time, urllib.request
d=subprocess.Popen([os.environ.get('CHROMEWEBDRIVER','/usr/bin')+'/chromedriver','--port=9515'],stdout=subprocess.DEVNULL); base='http://127.0.0.1:9515'
def ask(way,path,body=None):
    r=urllib.request.Request(base+path,method=way,data=None if body is None else json.dumps(body).encode(),headers={'Content-Type':'application/json'}); return json.load(urllib.request.urlopen(r,timeout=60))['value']
try:
    for _ in range(50):
        try: ask('GET','/status'); break
        except OSError: time.sleep(.2)
    s='/session/'+ask('POST','/session',{'capabilities':{'alwaysMatch':{'goog:chromeOptions':{'args':['--headless=new','--no-sandbox','--hide-scrollbars','--window-size=1024,768']+(['--user-data-dir='+os.environ['PROFILE']] if 'PROFILE' in os.environ else [])}}}})['sessionId']
    ask('POST',s+'/url',{'url':sys.argv[1]}); t0=time.time()
    while (t:=ask('GET',s+'/title')).endswith('...') and time.time()-t0<40: time.sleep(.1)
    print(f'LOOK title "{t}" after {time.time()-t0:.1f} s'); open(sys.argv[2],'wb').write(base64.b64decode(ask('GET',s+'/screenshot'))); ask('DELETE',s)
finally: d.kill()
