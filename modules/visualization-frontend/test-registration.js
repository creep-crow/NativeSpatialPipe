import assert from 'node:assert/strict';
import {performance} from 'node:perf_hooks';
import {weightedProcrustes,robustRegister,groupRigidConsensus} from './navigation-core.js';
const norm=a=>Math.hypot(...a),sub=(a,b)=>a.map((x,i)=>x-b[i]);
const angle=.27,c=Math.cos(angle),s=Math.sin(angle),translate=[.24,-.11,.19];
const rotate=p=>[c*p[0]+s*p[2],p[1],-s*p[0]+c*p[2]];
const source=Array.from({length:30},(_,i)=>[Math.sin(i*2.399)*3,(i%7-3)*.47,Math.cos(i*1.13)*2.4]);
const pairs=source.map((a,i)=>({a,b:i<17?rotate(a).map((x,k)=>x+translate[k]):[Math.sin(i*3.1)*5,Math.cos(i*1.7)*3,Math.sin(i*4.2)*6],prior:i<17?1:.3}));
const fit=robustRegister(pairs,{metric:true,iterations:128});
assert(fit&&!fit.degenerate&&fit.inlierRatio>.53);
assert(norm(sub(fit.t,translate))<.02);
assert(norm(sub(fit.r,[c,0,s,0,1,0,-s,0,c]))<.02);
const directionPairs=pairs.map((p,i)=>({a:p.a.map(x=>x/norm(p.a)),b:(i<17?rotate(p.a):p.b).map(x=>x/norm(i<17?rotate(p.a):p.b)),prior:p.prior}));
const directionFit=robustRegister(directionPairs,{metric:false,iterations:128});
assert(directionFit);assert.deepEqual(directionFit.t,[0,0,0]);
const exact=weightedProcrustes(pairs.slice(0,17),pairs.slice(0,17).map(()=>1),true);
assert(norm(sub(exact.t,translate))<1e-9);
const degenerate=Array.from({length:12},(_,i)=>({a:[0,0,i],b:[0,0,i+1],prior:1}));
assert(robustRegister(degenerate,{metric:true})===null||robustRegister(degenerate,{metric:true}).degenerate);

// Edge cases: all-zero weights return null; sparse weights match filtered subset.
assert.equal(weightedProcrustes(pairs.slice(0,10),Array(10).fill(0),true),null);
const sparseWeights=pairs.map((_,i)=>i<8?1:0);
const sparseFit=weightedProcrustes(pairs,sparseWeights,true);
const denseFit=weightedProcrustes(pairs.slice(0,8),Array(8).fill(1),true);
assert(sparseFit&&denseFit);
for(let i=0;i<9;i++)assert(Math.abs(sparseFit.r[i]-denseFit.r[i])<1e-12);
for(let i=0;i<3;i++)assert(Math.abs(sparseFit.t[i]-denseFit.t[i])<1e-12);

// Pre-refactor reference implementation for exact equivalence and before/after benchmarking.
const refDot=(a,b)=>a[0]*b[0]+a[1]*b[1]+a[2]*b[2];
const refAdd=(a,b)=>a.map((x,i)=>x+b[i]);
const refScale=(a,k)=>a.map(x=>x*k);
const refUnit=a=>refScale(a,1/(norm(a)||1));
const refApply=(r,p)=>[refDot(r.slice(0,3),p),refDot(r.slice(3,6),p),refDot(r.slice(6,9),p)];
const refClamp=(x,a,b)=>Math.max(a,Math.min(b,x));
const refMedian=a=>{const v=[...a].sort((x,y)=>x-y);return v[Math.floor(v.length/2)]||0;};
function refLargestEigen4(matrix){
  const a=matrix.map(row=>[...row]),v=Array.from({length:4},(_,i)=>Array.from({length:4},(_,j)=>+(i===j)));
  for(let step=0;step<40;step++){
    let p=0,q=1;for(let i=0;i<4;i++)for(let j=i+1;j<4;j++)if(Math.abs(a[i][j])>Math.abs(a[p][q]))[p,q]=[i,j];
    if(Math.abs(a[p][q])<1e-12)break;
    const theta=.5*Math.atan2(2*a[p][q],a[q][q]-a[p][p]),co=Math.cos(theta),si=Math.sin(theta);
    for(let k=0;k<4;k++)if(k!==p&&k!==q){const x=a[k][p],y=a[k][q];a[k][p]=a[p][k]=co*x-si*y;a[k][q]=a[q][k]=si*x+co*y;}
    const pp=a[p][p],qq=a[q][q],pq=a[p][q];a[p][p]=co*co*pp+si*si*qq-2*co*si*pq;a[q][q]=si*si*pp+co*co*qq+2*co*si*pq;a[p][q]=a[q][p]=0;
    for(let k=0;k<4;k++){const x=v[k][p],y=v[k][q];v[k][p]=co*x-si*y;v[k][q]=si*x+co*y;}
  }
  let index=0;for(let i=1;i<4;i++)if(a[i][i]>a[index][index])index=i;
  const q=v.map(row=>row[index]),length=Math.hypot(...q);return q.map(x=>x/length);
}
function refQuatMatrix([w,x,y,z]){return [1-2*(y*y+z*z),2*(x*y-z*w),2*(x*z+y*w),2*(x*y+z*w),1-2*(x*x+z*z),2*(y*z-x*w),2*(x*z-y*w),2*(y*z+x*w),1-2*(x*x+y*y)];}
function refWeightedProcrustes(list,weights,metric=false){
  let weight=0,ca=[0,0,0],cb=[0,0,0];for(let i=0;i<list.length;i++){const w=weights[i];if(w<=0)continue;weight+=w;ca=refAdd(ca,refScale(list[i].a,w));cb=refAdd(cb,refScale(list[i].b,w));}
  if(weight<=0)return null;ca=metric?refScale(ca,1/weight):[0,0,0];cb=metric?refScale(cb,1/weight):[0,0,0];
  const h=Array.from({length:3},()=>[0,0,0]);let variance=0;
  for(let i=0;i<list.length;i++){const w=weights[i];if(w<=0)continue;const a=sub(list[i].a,ca),b=sub(list[i].b,cb);variance+=w*refDot(a,a);for(let j=0;j<3;j++)for(let k=0;k<3;k++)h[j][k]+=w*a[j]*b[k];}
  if(variance/weight<1e-9)return null;
  const [[xx,xy,xz],[yx,yy,yz],[zx,zy,zz]]=h;
  const n=[[xx+yy+zz,yz-zy,zx-xz,xy-yx],[yz-zy,xx-yy-zz,xy+yx,zx+xz],[zx-xz,xy+yx,-xx+yy-zz,yz+zy],[xy-yx,zx+xz,yz+zy,-xx-yy+zz]];
  const r=refQuatMatrix(refLargestEigen4(n)),t=metric?sub(cb,refApply(r,ca)):[0,0,0];
  return {r,t};
}
function refGeometry(list,weights,metric){
  let total=0,center=[0,0,0];for(let i=0;i<list.length;i++){total+=weights[i];center=refAdd(center,refScale(list[i].a,weights[i]));}center=metric?refScale(center,1/(total||1)):[0,0,0];
  const matrix=Array.from({length:3},()=>[0,0,0]);for(let i=0;i<list.length;i++){const a=sub(list[i].a,center),w=weights[i];for(let j=0;j<3;j++)for(let k=0;k<3;k++)matrix[j][k]+=w*a[j]*a[k]/(total||1);}
  const trace=matrix[0][0]+matrix[1][1]+matrix[2][2];if(trace<1e-6)return 0;
  let v=refUnit([1,.37,.11]);for(let i=0;i<12;i++)v=refUnit(matrix.map(row=>refDot(row,v)));
  const dominant=refDot(v,matrix.map(row=>refDot(row,v)));
  return refClamp((trace-dominant)/(trace*.3),0,1);
}
const refResidual=(pair,model)=>norm(sub(pair.b,refAdd(refApply(model.r,pair.a),model.t)));
function refRobustRegister(list,{metric=false,iterations=64,threshold}={}){
  if(list.length<6)return null;
  const scaleValue=refMedian(list.map(p=>norm(p.a)))||1,gate=threshold??(metric?Math.max(.012,scaleValue*.008):.025);
  let seed=0x9e3779b9,best=null;
  const random=()=>{seed=(Math.imul(seed,1664525)+1013904223)>>>0;return seed%list.length;};
  for(let n=0;n<iterations;n++){
    const ids=new Set();while(ids.size<3)ids.add(random());
    const w=list.map((_,i)=>ids.has(i)?1:0),model=refWeightedProcrustes(list,w,metric);if(!model||refGeometry(list,w,metric)<.08)continue;
    const errors=list.map(p=>refResidual(p,model));let support=0,score=0;
    for(let i=0;i<errors.length;i++)if(errors[i]<gate){support++;score+=(list[i].prior??1)*(1-errors[i]/gate);}
    if(!best||score>best.score)best={fit:model,score,support};
    if(support/list.length>.92&&score>list.length*.82)break;
  }
  if(!best||best.support<6)return null;
  let model=best.fit,weights=[],errors=[];
  for(let step=0;step<6;step++){
    errors=list.map(p=>refResidual(p,model));const med=refMedian(errors),mad=refMedian(errors.map(x=>Math.abs(x-med)));
    const robustScale=Math.max(gate*.25,1.4826*mad),huber=Math.min(gate,2.5*robustScale);
    weights=errors.map((e,i)=>e>gate*2?0:(list[i].prior??1)*Math.min(1,huber/Math.max(e,1e-9)));
    const next=refWeightedProcrustes(list,weights,metric);if(!next)break;model=next;
  }
  errors=list.map(p=>refResidual(p,model));const inliers=errors.filter(e=>e<=gate).length,ratio=inliers/list.length;
  const spread=refGeometry(list,weights,metric),error=refMedian(errors),confidence=refClamp(ratio*spread*(1-error/(gate*2)),0,1);
  return {...model,errors,inlierRatio:ratio,geometry:spread,degenerate:spread<.35,error,threshold:gate,confidence,weights};
}
function refGroupRigidConsensus(list,scale,gate,globalRotation){
  if(list.length<24||!globalRotation)return {valid:false,groups:0,confidence:0};
  const globalYaw=Math.atan2(globalRotation[2],globalRotation[8]);
  const bins=[[],[],[],[]];
  for(const p of list)bins[(p.a[0]>=0?1:0)+2*(norm(p.a)>=scale?1:0)].push(p);
  const estimates=[];
  for(let index=0;index<4;index++){
    if(bins[index].length<12)continue;
    const model=refRobustRegister(bins[index],{metric:true,threshold:gate,iterations:24});
    if(!model||model.inlierRatio<.5||model.geometry<.12||model.error>gate*1.5)continue;
    const yaw=Math.atan2(model.r[2],model.r[8]),pitch=Math.asin(refClamp(-model.r[5],-1,1));
    if(Math.abs(Math.atan2(Math.sin(yaw-globalYaw),Math.cos(yaw-globalYaw)))>Math.max(.06,Math.abs(globalYaw)*.18))continue;
    estimates.push({index,yaw,pitch,ratio:model.inlierRatio,size:bins[index].length});
  }
  if(estimates.length<3)return {valid:false,groups:estimates.length,confidence:0};
  const yaw=refMedian(estimates.map(x=>x.yaw)),pitch=refMedian(estimates.map(x=>x.pitch));
  const spread=Math.max(...estimates.map(x=>Math.abs(x.yaw-yaw)));
  if(spread>Math.max(.055,Math.abs(yaw)*.16))return {valid:false,groups:estimates.length,confidence:0};
  const meanRatio=estimates.reduce((sum,x)=>sum+x.ratio,0)/estimates.length;
  return {valid:true,groups:estimates.length,confidence:refClamp(meanRatio*.75+.2-spread,0,1),yaw,pitch,spread};
}

function makeSeededScene(count,inlierFraction,{metric=true,seed=0x13579bdf}={}){
  let state=seed>>>0;
  const next=()=>{state=(Math.imul(state,1664525)+1013904223)>>>0;return state/0x100000000;};
  const yaw=.19,pitch=-.07;
  const cy=Math.cos(yaw),sy=Math.sin(yaw),cp=Math.cos(pitch),sp=Math.sin(pitch);
  const rot=[cy,sy*sp,sy*cp,0,cp,-sp,-sy,cy*sp,cy*cp];
  const tr=metric?[.35,-.14,.28]:[0,0,0];
  const inlierCount=Math.round(count*inlierFraction);
  const out=[];
  for(let i=0;i<count;i++){
    const side=i%2===0?-1:1;
    const radius=i%4<2?(1.5+next()*3.5):(6+next()*6);
    const theta=(next()-.5)*Math.PI*.85;
    const rawA=[side*Math.max(.6,Math.abs(Math.cos(theta))*radius),(next()-.5)*3.5,Math.sin(theta)*radius];
    const a=metric?rawA:refUnit(rawA);
    let b;
    if(i<inlierCount){
      const noise=(next()-.5)*(metric?.004:.001);
      const rotA=refApply(rot,a);
      const rawB=[rotA[0]+tr[0]+noise,rotA[1]+tr[1]-noise*.5,rotA[2]+tr[2]+noise*.7];
      b=metric?rawB:refUnit(rawB);
    }else{
      const rawB=[(next()-.5)*14,(next()-.5)*6,(next()-.5)*14];
      b=metric?rawB:refUnit(rawB);
    }
    out.push({a,b,prior:i<inlierCount?.95:.35});
  }
  return out;
}

function assertClose(actual,expected,tol,label){
  assert(Math.abs(actual-expected)<=tol,`${label}: expected ${expected}, got ${actual} (diff ${Math.abs(actual-expected)})`);
}

function assertRegisterEquivalent(scene,options,label){
  const actual=robustRegister(scene,options);
  const expected=refRobustRegister(scene,options);
  if(expected===null){assert.equal(actual,null,`${label}: expected null`);return {actual,expected};}
  assert(actual!==null,`${label}: expected non-null fit`);
  const tol=1e-12;
  for(let i=0;i<9;i++)assertClose(actual.r[i],expected.r[i],tol,`${label}.r[${i}]`);
  for(let i=0;i<3;i++)assertClose(actual.t[i],expected.t[i],tol,`${label}.t[${i}]`);
  assertClose(actual.inlierRatio,expected.inlierRatio,tol,`${label}.inlierRatio`);
  assertClose(actual.error,expected.error,tol,`${label}.error`);
  assertClose(actual.geometry,expected.geometry,tol,`${label}.geometry`);
  assertClose(actual.confidence,expected.confidence,tol,`${label}.confidence`);
  assert.equal(actual.degenerate,expected.degenerate,`${label}.degenerate`);
  assert.equal(actual.weights.length,expected.weights.length,`${label}.weights.length`);
  for(let i=0;i<expected.weights.length;i++)assertClose(actual.weights[i],expected.weights[i],tol,`${label}.weights[${i}]`);
  return {actual,expected};
}

for(const count of [16,64,128]){
  for(const frac of [.6,.95]){
    const metricScene=makeSeededScene(count,frac,{metric:true,seed:count*1009+Math.round(frac*100)});
    const scale=refMedian(metricScene.map(p=>norm(p.a)))||1;
    const gate=refClamp(scale*.05,.35,2);
    const {actual,expected}=assertRegisterEquivalent(metricScene,{metric:true,threshold:gate},`metric-${count}-${frac}`);
    if(actual&&expected){
      const actualGroup=groupRigidConsensus(metricScene.map(p=>({...p,prior:1})),scale,gate,actual.r);
      const expectedGroup=refGroupRigidConsensus(metricScene.map(p=>({...p,prior:1})),scale,gate,expected.r);
      assert.equal(actualGroup.valid,expectedGroup.valid,`group-${count}-${frac}.valid`);
      assert.equal(actualGroup.groups,expectedGroup.groups,`group-${count}-${frac}.groups`);
      assertClose(actualGroup.confidence,expectedGroup.confidence,1e-12,`group-${count}-${frac}.confidence`);
      if(expectedGroup.valid){
        assertClose(actualGroup.yaw,expectedGroup.yaw,1e-12,`group-${count}-${frac}.yaw`);
        assertClose(actualGroup.pitch,expectedGroup.pitch,1e-12,`group-${count}-${frac}.pitch`);
        assertClose(actualGroup.spread,expectedGroup.spread,1e-12,`group-${count}-${frac}.spread`);
      }
    }
    const dirScene=makeSeededScene(count,frac,{metric:false,seed:count*2027+Math.round(frac*100)});
    assertRegisterEquivalent(dirScene,{metric:false},`direction-${count}-${frac}`);
  }
}

console.log('PASS weighted rigid fit, direction-only no translation, 43% independent outliers, geometry degeneration, deterministic equivalence');

if(process.argv.includes('--bench')){
  const configs=[
    {count:16,inlierFraction:.6,runs:80},
    {count:16,inlierFraction:.95,runs:120},
    {count:64,inlierFraction:.6,runs:40},
    {count:64,inlierFraction:.95,runs:80},
    {count:128,inlierFraction:.6,runs:25},
    {count:128,inlierFraction:.95,runs:60},
  ];
  const measure=(fn,runs)=>{
    for(let i=0;i<5;i++)fn();
    const start=performance.now();
    for(let i=0;i<runs;i++)fn();
    return (performance.now()-start)/runs;
  };
  const rows=[];
  for(const {count,inlierFraction,runs} of configs){
    const scene=makeSeededScene(count,inlierFraction,{metric:true,seed:count*1009+Math.round(inlierFraction*100)});
    const cohortScene=scene.map(p=>({...p,prior:1}));
    const scale=refMedian(scene.map(p=>norm(p.a)))||1;
    const gate=refClamp(scale*.05,.35,2);
    const refGlobal=refRobustRegister(scene,{metric:true,threshold:gate});
    const newGlobal=robustRegister(scene,{metric:true,threshold:gate});
    const beforeGlobalMs=measure(()=>refRobustRegister(scene,{metric:true,threshold:gate}),runs);
    const beforeCohortMs=refGlobal?measure(()=>refGroupRigidConsensus(cohortScene,scale,gate,refGlobal.r),runs):0;
    const afterGlobalMs=measure(()=>robustRegister(scene,{metric:true,threshold:gate}),runs);
    const afterCohortMs=newGlobal?measure(()=>groupRigidConsensus(cohortScene,scale,gate,newGlobal.r),runs):0;
    const beforeTotalMs=beforeGlobalMs+beforeCohortMs;
    const afterTotalMs=afterGlobalMs+afterCohortMs;
    rows.push({
      pairs:count,
      inliers:`${Math.round(inlierFraction*100)}%`,
      beforeGlobalMs:+beforeGlobalMs.toFixed(3),
      beforeCohortMs:+beforeCohortMs.toFixed(3),
      beforeTotalMs:+beforeTotalMs.toFixed(3),
      afterGlobalMs:+afterGlobalMs.toFixed(3),
      afterCohortMs:+afterCohortMs.toFixed(3),
      afterTotalMs:+afterTotalMs.toFixed(3),
      speedup:+((beforeTotalMs/afterTotalMs).toFixed(2)),
    });
  }
  console.log(JSON.stringify({node:process.version,benchmark:rows},null,2));
}
