# fox.py TESTSDIR WORKDIR RUN...: the js= steps of these runs of walktest.sh in a headless Firefox with a profile of its own; says what the title reads and what the walk wants.
import json,os,pathlib,re,socket,subprocess,sys,time
T,D=pathlib.Path(sys.argv[1]),pathlib.Path(sys.argv[2]); D.mkdir(); (D/'profile').mkdir()
text=(T/'walktest.sh').read_text()
(D/'plain.html').write_text(text.split("cat > one/a.html <<'PAGE'\n",1)[1].split('PAGE\n',1)[0])
quiet={'marionette.port':28289,'browser.shell.checkDefaultBrowser':False,'datareporting.policy.dataSubmissionEnabled':False,'toolkit.telemetry.enabled':False,'app.update.enabled':False,'network.captive-portal-service.enabled':False,'network.connectivity-service.enabled':False,'browser.safebrowsing.malware.enabled':False,'browser.safebrowsing.phishing.enabled':False,'services.settings.server':'http://localhost:1/','extensions.update.enabled':False,'app.normandy.enabled':False,'browser.startup.homepage':'about:blank','browser.newtabpage.enabled':False}
(D/'profile/user.js').write_text(''.join(f'user_pref({json.dumps(k)}, {json.dumps(v)});\n' for k,v in quiet.items()))
server=subprocess.Popen([sys.executable,'-B',str(T/'takenserve.py'),str(D)],stdout=subprocess.PIPE,stderr=open(D/'server.log','w'),text=True); port=server.stdout.readline().strip()
fox=subprocess.Popen([os.environ.get('FOX','/Applications/Firefox.app/Contents/MacOS/firefox'),'-headless','-no-remote','-marionette','-profile',str((D/'profile').resolve())],stdout=open(D/'fox.log','w'),stderr=subprocess.STDOUT)
try:
    for _ in range(150):
        try: s=socket.create_connection(('127.0.0.1',28289),2); break
        except OSError:
            if fox.poll() is not None: raise SystemExit('firefox went: '+(D/'fox.log').read_text()[-300:])
            time.sleep(.2)
    f=s.makefile('rb'); s.settimeout(40)
    def hear():
        n=b''
        while (c:=f.read(1))!=b':': n+=c
        return json.loads(f.read(int(n)))
    hear(); k=0
    def do(what,**p):
        global k; k+=1; m=json.dumps([0,k,what,p]).encode(); s.sendall(str(len(m)).encode()+b':'+m); a=hear()
        if a[2]: raise SystemExit(f'{what}: {a[2]["error"]} {a[2]["message"][:200]}')
        return a[3]
    print('firefox',do('WebDriver:NewSession',capabilities={})['capabilities']['browserVersion'],'port',port)
    names=dict(re.findall(r'^(\w+)="(.*)"$',text,re.M)); title=lambda: do('WebDriver:GetTitle')['value']
    for run in sys.argv[3:]:
        body=re.search(rf'^run {run}(?: --\w+)? <<STEPS\n(.*?)^STEPS$',text,re.M|re.S)[1]
        do('WebDriver:Navigate',url=f'http://localhost:{port}/clean.html')
        do('WebDriver:ExecuteAsyncScript',script="const done=arguments[0]; (async () => { for (const r of await navigator.serviceWorker.getRegistrations()) await r.unregister(); for (const n of await caches.keys()) await caches.delete(n); })().then(done,done)",args=[])
        for line in body.splitlines():
            step,want=line.rsplit(' => ',1); step=re.sub(r'\$(\w+)',lambda m: {'web':f'http://localhost:{port}'}.get(m[1],names.get(m[1],m[0])),step)
            what,_,rest=step.partition('=')
            if what=='open': do('WebDriver:Navigate',url=rest); continue
            if what=='reload': do('WebDriver:Refresh'); time.sleep(.3); continue
            if what!='js': print(f'  ({what} left out)'); continue
            do('WebDriver:ExecuteScript',script=rest,args=[]); end=time.time()+8
            while (t:=title())=='...' and time.time()<end: time.sleep(.05)
            time.sleep(.3); t=title(); print('right' if t==want.split(' | ')[0] else 'OTHER',run,'|',t,'| wanted',want.split(' | ')[0])
finally:
    fox.terminate(); server.terminate(); fox.wait(20); server.wait(5)
