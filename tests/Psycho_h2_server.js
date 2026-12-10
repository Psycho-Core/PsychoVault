// PsychoVault test fixture: an HTTP/2 server (Node's own implementation, so independent of mine) that pv-net talks to over cleartext h2c.
const http2=require('http2'),zlib=require('zlib');
const big=Buffer.alloc(3*1024*1024);for(let i=0;i<big.length;i++)big[i]=(i*31+(i>>8))&255;
let conns=0;
const s=http2.createServer({settings:{initialWindowSize:65535}});
s.on('connection',()=>{conns++;});
s.on('stream',(st,h)=>{
  const p=h[':path'];
  if(p==='/small'){st.respond({':status':200,'content-type':'text/plain','x-conns':String(conns)});st.end('hello h2');}
  else if(p==='/big'){st.respond({':status':200,'content-type':'application/octet-stream'});st.end(big);}
  else if(p==='/gzip'){st.respond({':status':200,'content-encoding':'gzip','content-type':'text/html'});st.end(zlib.gzipSync('<p>'+'gz '.repeat(5000)+'</p>'));}
  else if(p==='/br'){st.respond({':status':200,'content-encoding':'br','content-type':'text/html'});st.end(zlib.brotliCompressSync('<p>'+'br '.repeat(5000)+'</p>'));}
  else if(p==='/404'){st.respond({':status':404});st.end('nope');}
  else if(p==='/redirect'){st.respond({':status':302,'location':'/small'});st.end();}
  else if(p==='/headers'){const o={':status':200};for(let i=0;i<60;i++)o['x-h-'+i]='v'.repeat(300+i);st.respond(o);st.end('ok');}
  else if(p==='/trailers'){st.respond({':status':200},{waitForTrailers:true});st.on('wantTrailers',()=>st.sendTrailers({'x-t':'1'}));st.end('t');}
  else if(p==='/echo'){const c=[];st.on('data',d=>c.push(d));st.on('end',()=>{const b=Buffer.concat(c);st.respond({':status':200,'x-len':String(b.length)});st.end(b);});}
  else if(p==='/info'){st.respond({':status':200,'content-type':'text/plain'});st.end(JSON.stringify({method:h[':method'],auth:h[':authority'],ua:h['user-agent'],ae:h['accept-encoding'],cookie:h['cookie']}));}
  else{st.respond({':status':200});st.end('default');}
});
s.listen(0,'127.0.0.1',()=>{console.log(s.address().port);});
