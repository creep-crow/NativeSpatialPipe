// Robust weighted rigid registration. All arrays are row-major; no audio thread work.
const UNIT_WEIGHTS=[1,1,1];
const norm=a=>Math.hypot(a[0],a[1],a[2]);
const apply=(r,p)=>[r[0]*p[0]+r[1]*p[1]+r[2]*p[2],r[3]*p[0]+r[4]*p[1]+r[5]*p[2],r[6]*p[0]+r[7]*p[1]+r[8]*p[2]];
const clamp=(x,a,b)=>Math.max(a,Math.min(b,x));
const median=a=>{const v=[...a].sort((x,y)=>x-y);return v[Math.floor(v.length/2)]||0;};
function largestEigen4(matrix){
  const a=matrix.map(row=>[...row]),v=Array.from({length:4},(_,i)=>Array.from({length:4},(_,j)=>+(i===j)));
  for(let step=0;step<40;step++){
    let p=0,q=1;for(let i=0;i<4;i++)for(let j=i+1;j<4;j++)if(Math.abs(a[i][j])>Math.abs(a[p][q]))[p,q]=[i,j];
    if(Math.abs(a[p][q])<1e-12)break;
    const angle=.5*Math.atan2(2*a[p][q],a[q][q]-a[p][p]),c=Math.cos(angle),s=Math.sin(angle);
    for(let k=0;k<4;k++)if(k!==p&&k!==q){const x=a[k][p],y=a[k][q];a[k][p]=a[p][k]=c*x-s*y;a[k][q]=a[q][k]=s*x+c*y;}
    const pp=a[p][p],qq=a[q][q],pq=a[p][q];a[p][p]=c*c*pp+s*s*qq-2*c*s*pq;a[q][q]=s*s*pp+c*c*qq+2*c*s*pq;a[p][q]=a[q][p]=0;
    for(let k=0;k<4;k++){const x=v[k][p],y=v[k][q];v[k][p]=c*x-s*y;v[k][q]=s*x+c*y;}
  }
  let index=0;for(let i=1;i<4;i++)if(a[i][i]>a[index][index])index=i;
  const q=v.map(row=>row[index]),length=Math.hypot(...q);return q.map(x=>x/length);
}
function quatMatrix([w,x,y,z]){return [1-2*(y*y+z*z),2*(x*y-z*w),2*(x*z+y*w),2*(x*y+z*w),1-2*(x*x+z*z),2*(y*z-x*w),2*(x*z-y*w),2*(y*z+x*w),1-2*(x*x+y*y)];}
export function weightedProcrustes(pairs,weights,metric=false){
  let weight=0,cax=0,cay=0,caz=0,cbx=0,cby=0,cbz=0;
  for(let i=0;i<pairs.length;i++){
    const w=weights[i];if(w<=0)continue;
    const a=pairs[i].a,b=pairs[i].b;
    weight+=w;cax+=a[0]*w;cay+=a[1]*w;caz+=a[2]*w;cbx+=b[0]*w;cby+=b[1]*w;cbz+=b[2]*w;
  }
  if(weight<=0)return null;
  if(metric){const inv=1/weight;cax*=inv;cay*=inv;caz*=inv;cbx*=inv;cby*=inv;cbz*=inv;}
  else{cax=cay=caz=cbx=cby=cbz=0;}
  let xx=0,xy=0,xz=0,yx=0,yy=0,yz=0,zx=0,zy=0,zz=0,variance=0;
  for(let i=0;i<pairs.length;i++){
    const w=weights[i];if(w<=0)continue;
    const a=pairs[i].a,b=pairs[i].b;
    const ax=a[0]-cax,ay=a[1]-cay,az=a[2]-caz;
    const bx=b[0]-cbx,by=b[1]-cby,bz=b[2]-cbz;
    variance+=w*(ax*ax+ay*ay+az*az);
    const wax=w*ax,way=w*ay,waz=w*az;
    xx+=wax*bx;xy+=wax*by;xz+=wax*bz;
    yx+=way*bx;yy+=way*by;yz+=way*bz;
    zx+=waz*bx;zy+=waz*by;zz+=waz*bz;
  }
  if(variance/weight<1e-9)return null;
  const n=[[xx+yy+zz,yz-zy,zx-xz,xy-yx],[yz-zy,xx-yy-zz,xy+yx,zx+xz],[zx-xz,xy+yx,-xx+yy-zz,yz+zy],[xy-yx,zx+xz,yz+zy,-xx-yy+zz]];
  const r=quatMatrix(largestEigen4(n));
  const t=metric?[cbx-(r[0]*cax+r[1]*cay+r[2]*caz),cby-(r[3]*cax+r[4]*cay+r[5]*caz),cbz-(r[6]*cax+r[7]*cay+r[8]*caz)]:[0,0,0];
  return {r,t};
}
function geometry(pairs,weights,metric){
  let total=0,cx=0,cy=0,cz=0;
  for(let i=0;i<pairs.length;i++){
    const w=weights[i];if(w<=0)continue;
    const a=pairs[i].a;
    total+=w;cx+=a[0]*w;cy+=a[1]*w;cz+=a[2]*w;
  }
  if(total<=0)return 0;
  const invTotal=1/total;
  if(metric){cx*=invTotal;cy*=invTotal;cz*=invTotal;}else{cx=cy=cz=0;}
  let m00=0,m01=0,m02=0,m10=0,m11=0,m12=0,m20=0,m21=0,m22=0;
  for(let i=0;i<pairs.length;i++){
    const w=weights[i];if(w<=0)continue;
    const a=pairs[i].a,ax=a[0]-cx,ay=a[1]-cy,az=a[2]-cz;
    const f=w*invTotal,fx=f*ax,fy=f*ay,fz=f*az;
    m00+=fx*ax;m01+=fx*ay;m02+=fx*az;
    m10+=fy*ax;m11+=fy*ay;m12+=fy*az;
    m20+=fz*ax;m21+=fz*ay;m22+=fz*az;
  }
  const trace=m00+m11+m22;if(trace<1e-6)return 0;
  // Directional constraint requires two well-separated axes; SE(3) also needs spatial spread.
  let v0=1,v1=.37,v2=.11,vl=Math.hypot(v0,v1,v2)||1;v0/=vl;v1/=vl;v2/=vl;
  for(let i=0;i<12;i++){
    const n0=m00*v0+m01*v1+m02*v2,n1=m10*v0+m11*v1+m12*v2,n2=m20*v0+m21*v1+m22*v2;
    const l=Math.hypot(n0,n1,n2)||1;v0=n0/l;v1=n1/l;v2=n2/l;
  }
  const dominant=v0*(m00*v0+m01*v1+m02*v2)+v1*(m10*v0+m11*v1+m12*v2)+v2*(m20*v0+m21*v1+m22*v2);
  return clamp((trace-dominant)/(trace*.3),0,1);
}
function residual(pair,fit){
  const a=pair.a,b=pair.b,r=fit.r,t=fit.t,ax=a[0],ay=a[1],az=a[2];
  return Math.hypot(
    b[0]-(r[0]*ax+r[1]*ay+r[2]*az+t[0]),
    b[1]-(r[3]*ax+r[4]*ay+r[5]*az+t[1]),
    b[2]-(r[6]*ax+r[7]*ay+r[8]*az+t[2]),
  );
}
export function robustRegister(pairs,{metric=false,iterations=64,threshold}={}){
  if(pairs.length<6)return null;
  const scaleValue=median(pairs.map(p=>norm(p.a)))||1,gate=threshold??(metric?Math.max(.012,scaleValue*.008):.025);
  let seed=0x9e3779b9,best=null;
  const random=()=>{seed=(Math.imul(seed,1664525)+1013904223)>>>0;return seed%pairs.length;};
  const subset=[null,null,null];
  for(let n=0;n<iterations;n++){
    let i0=random(),i1=random();while(i1===i0)i1=random();
    let i2=random();while(i2===i0||i2===i1)i2=random();
    if(i0>i1){const t=i0;i0=i1;i1=t;}
    if(i1>i2){const t=i1;i1=i2;i2=t;}
    if(i0>i1){const t=i0;i0=i1;i1=t;}
    subset[0]=pairs[i0];subset[1]=pairs[i1];subset[2]=pairs[i2];
    const fit=weightedProcrustes(subset,UNIT_WEIGHTS,metric);if(!fit||geometry(subset,UNIT_WEIGHTS,metric)<.08)continue;
    let support=0,score=0;
    for(let i=0;i<pairs.length;i++){const p=pairs[i],e=residual(p,fit);if(e<gate){support++;score+=(p.prior??1)*(1-e/gate);}}
    if(!best||score>best.score)best={fit,score,support};
    if(support/pairs.length>.92&&score>pairs.length*.82)break;
  }
  if(!best||best.support<6)return null;
  let fit=best.fit,weights=[],errors=[];
  for(let step=0;step<6;step++){
    errors=pairs.map(p=>residual(p,fit));const med=median(errors),mad=median(errors.map(x=>Math.abs(x-med)));
    const robustScale=Math.max(gate*.25,1.4826*mad),huber=Math.min(gate,2.5*robustScale);
    weights=errors.map((e,i)=>e>gate*2?0:(pairs[i].prior??1)*Math.min(1,huber/Math.max(e,1e-9)));
    const next=weightedProcrustes(pairs,weights,metric);if(!next)break;fit=next;
  }
  errors=pairs.map(p=>residual(p,fit));const inliers=errors.filter(e=>e<=gate).length,ratio=inliers/pairs.length;
  const spread=geometry(pairs,weights,metric),error=median(errors),confidence=clamp(ratio*spread*(1-error/(gate*2)),0,1);
  return {...fit,errors,inlierRatio:ratio,geometry:spread,degenerate:spread<.35,error,threshold:gate,confidence,weights};
}

// Translation-direction evidence from many identities after compensating a plausible shared rotation.
// Coordinates may be source units; this never labels a measured observer displacement.
export function directionalConsensus(pairs,rotation,scale,dt){
  if(pairs.length<12||!rotation||dt<=0)return [null,null];
  const gate=clamp(scale*.035,.25,1.3),radius=scale,axes=[0,2];
  return axes.map(axis=>{
    const samples=pairs.map(p=>({position:p.a,delta:p.b[axis]-apply(rotation,p.a)[axis]}));
    const center=median(samples.map(x=>x.delta)),sign=Math.sign(center);
    if(!sign||Math.abs(center)<Math.max(.08,scale*.005))return null;
    const agreeing=samples.filter(x=>Math.abs(x.delta-center)<=gate),vote=samples.filter(x=>x.delta*sign>Math.max(.05,Math.abs(center)*.2));
    const sectors=new Set(agreeing.map(x=>`${x.position[0]>=0?'R':'L'}${x.position[2]>=0?'B':'F'}${norm(x.position)>=radius?'n':'f'}`));
    const support=agreeing.length/samples.length,agreement=vote.length/samples.length;
    const gain=median(samples.map(x=>Math.abs(x.delta)))-median(samples.map(x=>Math.abs(x.delta-center)));
    if(agreeing.length<12||support<.45||agreement<.58||sectors.size<5||gain<Math.max(.05,scale*.002))return null;
    return {axis,value:center/dt,confidence:clamp((support+agreement)*.5*(sectors.size/8)*clamp(gain/gate,0,1),0,1),support,agreement,sectors:sectors.size};
  });
}

// Cross-check a global transform against four spatial cohorts, each with its own rigid fit.
// Three agreeing cohorts necessarily cover both horizontal sides and both range bands.
export function groupRigidConsensus(pairs,scale,gate,globalRotation){
  if(pairs.length<24||!globalRotation)return {valid:false,groups:0,confidence:0};
  const globalYaw=Math.atan2(globalRotation[2],globalRotation[8]);
  const bins=[[],[],[],[]];
  for(const p of pairs)bins[(p.a[0]>=0?1:0)+2*(norm(p.a)>=scale?1:0)].push(p);
  const estimates=[];
  for(let index=0;index<4;index++){
    if(bins[index].length<12)continue;
    const fit=robustRegister(bins[index],{metric:true,threshold:gate,iterations:24});
    if(!fit||fit.inlierRatio<.5||fit.geometry<.12||fit.error>gate*1.5)continue;
    const yaw=Math.atan2(fit.r[2],fit.r[8]),pitch=Math.asin(clamp(-fit.r[5],-1,1));
    if(Math.abs(Math.atan2(Math.sin(yaw-globalYaw),Math.cos(yaw-globalYaw)))>Math.max(.06,Math.abs(globalYaw)*.18))continue;
    estimates.push({index,yaw,pitch,ratio:fit.inlierRatio,size:bins[index].length});
  }
  if(estimates.length<3)return {valid:false,groups:estimates.length,confidence:0};
  const yaw=median(estimates.map(x=>x.yaw)),pitch=median(estimates.map(x=>x.pitch));
  const spread=Math.max(...estimates.map(x=>Math.abs(x.yaw-yaw)));
  if(spread>Math.max(.055,Math.abs(yaw)*.16))return {valid:false,groups:estimates.length,confidence:0};
  const meanRatio=estimates.reduce((s,x)=>s+x.ratio,0)/estimates.length;
  return {valid:true,groups:estimates.length,confidence:clamp(meanRatio*.75+.2-spread,0,1),yaw,pitch,spread};
}
