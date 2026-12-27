"""Loopback-only Legacy matchmaking prototype. Never expose this port publicly."""
import secrets, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from check_server import info

def available():
    try:
        m,n,slots,_,version=info(('192.168.1.3',27236))
        return m=='de_dust2' and n==0 and slots>=2 and version==b'1.38.8.1'
    except (OSError,ValueError,AssertionError,IndexError):
        return False

class Queue:
    def __init__(self,probe=available):
        self.q={}
        self.listings = {}
        self.probe=probe
        self.lock=threading.Lock()

    def remove(self,k):
        old=self.q.pop(k,None)
        if old and old['match']:
            for other in list(self.q):
                if self.q[other]['match']==old['match']:del self.q[other]

    def handle(self,line):
        with self.lock:
            now=time.monotonic()
            for k,t in list(self.q.items()):
                if t['expires']<=now:self.remove(k)
            op,*args=line.split()
            if op in ('register', 'unregister', 'nearby'):
                return self.directory(op, args, now)
            if op=='start':
                uid,mode,lobby,*others=map(int,args)
                party=[uid,*others]
                if len(party)>2 or len(set(party))!=len(party) or not all(0<i<2**32 for i in party):raise ValueError
                if not 0<=mode<2**32 or not 0<=lobby<2**64:raise ValueError
                if any(set(party).intersection(t['party']) for t in self.q.values()):return 'idle - 0'
                key=secrets.token_urlsafe(20)
                self.q[key]=dict(party=party,mode=mode,match=0,expires=now+15)
            elif op in ('poll','stop'):
                key,=args
                if op=='stop':self.remove(key)
                if key not in self.q:return 'idle - 0'
            else:raise ValueError
            t=self.q[key]
            if not t['match']:
                t['expires']=now+15
                if not any(x['match'] for x in self.q.values()):
                    pair=[t]
                    if len(t['party'])==1:
                        pair+= [x for x in self.q.values() if x is not t and x['mode']==t['mode'] and len(x['party'])==1][:1]
                    ids=[i for x in pair for i in x['party']]
                    if len(ids)==2 and self.probe():
                        match=secrets.randbits(62)+1
                        for x in pair:x.update(match=match,expires=now+30,roster=ids)
            if t['match']:return f"offer {key} {t['match']} "+' '.join(map(str,t['roster']))
            return f'queue {key} 0'

    def directory(self, op, args, now):
        uid, *fields = map(int, args)
        if not uid or any(not 0 <= v < 2**32 for v in [uid, *fields]):
            raise ValueError
        self.listings = {k: v for k, v in self.listings.items() if v[0] > now}
        if op == 'unregister':
            if fields:
                raise ValueError
            self.listings.pop(uid, None)
            return 'ok'
        if op == 'register':
            party, launcher, mode, group, apr, ark = fields
            if not party:
                raise ValueError
            self.listings[uid] = (now + 60, party, launcher, mode, group, apr, ark)
            return 'ok'
        launcher, mode, *groups = fields
        rows = []
        for owner, (_, party, client, game, group, apr, ark) in self.listings.items():
            if owner == uid or launcher != client or (mode and mode != game):
                continue
            if groups and group not in groups:
                continue
            rows.append(f'{owner} {party} {game} {group} {apr} {ark}')
            if len(rows) == 7:
                break
        return '\n'.join(rows)

queue=Queue()
class Handler(BaseHTTPRequestHandler):
    def log_message(self,*args):pass
    def do_POST(self):
        if self.path!='/match' or self.headers.get('Origin') or self.headers.get('Content-Type')!='application/octet-stream':
            return self.send_error(403)
        try:
            n=int(self.headers.get('Content-Length','0'))
            if not 0<n<=512:raise ValueError
            data=queue.handle(self.rfile.read(n).decode('ascii')).encode()
        except ValueError:return self.send_error(400)
        self.send_response(200)
        self.send_header('Content-Length',str(len(data)))
        self.end_headers()
        self.wfile.write(data)
if __name__=='__main__':ThreadingHTTPServer(('127.0.0.1',8783),Handler).serve_forever()
