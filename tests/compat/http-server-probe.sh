#!/bin/sh
# http.server de Python: localhost, 0.0.0.0, IP de red, 8 MB, puerto cerrado, 400
# conexiones abiertas y rafaga. Con --boot-test de qemu-drive.py y una NIC
# e1000e con hostfwd=tcp:127.0.0.1:18000-:8000; entre LISTO y FIN se puede probar
# desde fuera con curl. Todas las lineas empiezan por HTTPT:.
cd /usr/share
for i in $(seq 1 25); do ip addr 2>&1 | grep -q "10.0.2" && break; sleep 1; done
echo "HTTPT: ip"; ip addr 2>&1 | grep inet
python3 -m http.server > /tmp/h.log 2>&1 &
sleep 5
dd if=/dev/zero of=/tmp/big bs=1M count=8 2>/dev/null
(cd /tmp && python3 -m http.server 8001 >/dev/null 2>&1 &)
sleep 3
cat > /tmp/c.py <<'P'
import socket,time,threading
def get(h,p=8000,path="/"):
    t=time.time()
    try:
        s=socket.create_connection((h,p),8); s.settimeout(20); s.send(("GET %s HTTP/1.0\r\n\r\n"%path).encode())
        n=0; f=b""
        while True:
            b=s.recv(65536)
            if not b: break
            f=f or b[:15]; n+=len(b)
        return n,f,round(time.time()-t,3)
    except Exception as e: return "ERR",repr(e),round(time.time()-t,3)
for h in ("127.0.0.1","localhost","0.0.0.0","10.0.2.15"): print("HTTPT:",h,*get(h),flush=True)
print("HTTPT: 8MB",*get("127.0.0.1",8001,"/big"),flush=True)
print("HTTPT: cerrado",*get("127.0.0.1",9),flush=True)
# con 200 conexiones abiertas y sin uso, como un navegador
L=socket.socket(); L.bind(("127.0.0.1",7777)); L.listen(128); keep=[]
try:
    for i in range(200):
        c=socket.create_connection(("127.0.0.1",7777),5); a,_=L.accept(); keep+=[c,a]
except Exception as e: print("HTTPT: ERR con",len(keep),repr(e))
print("HTTPT: abiertas",len(keep),*get("127.0.0.1"),flush=True)
ok=[0]
def w():
    for _ in range(20):
        if get("127.0.0.1")[0]!="ERR": ok[0]+=1
T=[threading.Thread(target=w) for _ in range(8)]
t=time.time(); [x.start() for x in T]; [x.join() for x in T]
print("HTTPT: rafaga",ok[0],"de 160 en",round(time.time()-t,1),"s",flush=True)
P
python3 /tmp/c.py
echo "HTTPT: LISTO"
sleep 30
tail -3 /tmp/h.log
echo "HTTPT: FIN"
