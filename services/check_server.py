import socket
def info(endpoint=None):
 with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
  s.settimeout(2)
  if not endpoint:s.bind(('127.0.0.2',0))
  s.connect(endpoint or ('127.0.0.1',27025))
  q=b'\xff'*4+b'TSource Engine Query\0'
  s.send(q)
  d=s.recv(4096)
  if d[4]==65:
   s.send(q+d[5:9]);d=s.recv(4096)
  assert d[4]==73
  name,m,folder,game,b=d[6:].split(b'\0',4)
  return m.decode(),b[2],b[3],b[4],b[9:].split(bytes(1))[0]
if __name__=='__main__':print(info())


