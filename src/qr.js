"use strict";
/* A QR code for short addresses: byte mode, versions 1-5, level L, mask 0. */
function qrMatrix(text){
  const data=[...new TextEncoder().encode(text)],caps=[[19,7],[34,10],[55,15],[80,20],[108,26]];
  const version=caps.findIndex(c=>data.length<=c[0]-2)+1;
  if(!version)return null;
  const [words,check]=caps[version-1],bits=[];
  const push=(v,n)=>{for(let i=n-1;i>=0;i--)bits.push(v>>i&1)};
  push(4,4);push(data.length,8);data.forEach(b=>push(b,8));push(0,Math.min(4,words*8-bits.length));
  while(bits.length%8)bits.push(0);
  for(let pad=236;bits.length<words*8;pad^=236^17)push(pad,8);
  const bytes=[];for(let i=0;i<bits.length;i+=8)bytes.push(parseInt(bits.slice(i,i+8).join(""),2));
  const exp=[],log=[];for(let i=0,x=1;i<255;i++){exp[i]=x;log[x]=i;x=x<<1^(x&128?285:0)}
  const mul=(a,b)=>a&&b?exp[(log[a]+log[b])%255]:0;
  let gen=[1];for(let i=0;i<check;i++){const next=[...gen,0];gen.forEach((g,j)=>next[j+1]^=mul(g,exp[i]));gen=next}
  const rest=Array(check).fill(0);
  bytes.forEach(b=>{const f=b^rest.shift();rest.push(0);for(let i=0;i<check;i++)rest[i]^=mul(gen[i+1],f)});
  const size=17+4*version,m=[...Array(size)].map(()=>Array(size).fill(null));
  const set=(x,y,v)=>{if(x>=0&&y>=0&&x<size&&y<size)m[y][x]=v?1:0};
  for(const [ox,oy] of [[0,0],[size-7,0],[0,size-7]])
    for(let y=-1;y<8;y++)for(let x=-1;x<8;x++){const d=Math.max(Math.abs(x-3),Math.abs(y-3));set(ox+x,oy+y,d!==2&&d<4)}
  for(let i=8;i<size-8;i++){set(i,6,i%2===0);set(6,i,i%2===0)}
  if(version>1)for(let y=-2;y<3;y++)for(let x=-2;x<3;x++)set(size-7+x,size-7+y,Math.max(Math.abs(x),Math.abs(y))!==1);
  const format=0x77c4;
  for(let i=0;i<15;i++){const bit=format>>i&1;
    if(i<6)set(8,i,bit);else if(i<8)set(8,i+1,bit);else if(i===8)set(7,8,bit);else set(14-i,8,bit);
    if(i<8)set(size-1-i,8,bit);else set(8,size-15+i,bit)}
  set(8,size-8,1);
  const all=[...bytes,...rest];let at=0;
  for(let right=size-1,up=true;right>0;right-=2,up=!up){
    if(right===6)right--;
    for(let i=0;i<size;i++){const y=up?size-1-i:i;
      for(const x of [right,right-1])if(m[y][x]===null){
        const bit=at<all.length*8?all[at>>3]>>(7-at%8)&1:0;at++;m[y][x]=bit^((x+y)%2===0?1:0)}}}
  return m;
}
function qrSvg(text){
  const m=qrMatrix(text);if(!m)return"";
  const n=m.length+8;let d="";
  m.forEach((row,y)=>row.forEach((v,x)=>{if(v)d+=`M${x+4} ${y+4}h1v1h-1z`}));
  return `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 ${n} ${n}" width="180" height="180" shape-rendering="crispEdges"><path fill="#000" d="${d}"/></svg>`;
}
