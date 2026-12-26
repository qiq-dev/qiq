# A DNS server for tests/async_dns: answers every A query with 127.0.0.1
# after 0.3 seconds (and other queries with no answer), on 127.0.0.1:53.
import socket, struct, threading, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", 53))
def answer(data, addr):
    time.sleep(0.3)
    qid = data[:2]; flags = b"\x81\x80"
    q = data[12:]; end = q.index(b"\x00") + 5; question = q[:end]
    qtype = struct.unpack(">H", question[-4:-2])[0]
    if qtype == 1:
        rr = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton("127.0.0.1")
        s.sendto(qid + flags + struct.pack(">HHHH", 1, 1, 0, 0) + question + rr, addr)
    else:
        s.sendto(qid + flags + struct.pack(">HHHH", 1, 0, 0, 0) + question, addr)
while True:
    data, addr = s.recvfrom(512)
    threading.Thread(target=answer, args=(data, addr), daemon=True).start()
