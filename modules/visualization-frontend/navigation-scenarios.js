import {apply,rotation} from './navigation.js';
import {t} from './i18n.js';
const scenarioKeys={turn:'nav.scenario.turn',large:'nav.scenario.large',forward:'nav.scenario.forward',back:'nav.scenario.back',left:'nav.scenario.left',right:'nav.scenario.right',diagonal:'nav.scenario.diagonal',mixed:'nav.scenario.mixed',still:'nav.scenario.still',sparse:'nav.scenario.sparse',reuse:'nav.scenario.reuse',gap:'nav.scenario.gap'};
export const scenarios=Object.defineProperties({},Object.fromEntries(Object.entries(scenarioKeys).map(([id,key])=>[id,{enumerable:true,get:()=>t(key)}])));
export const metricScenario=name=>['forward','back','left','right','diagonal'].includes(name);
export function scenarioObjects(name,time){
  const angle=name==='large'?-Math.min(Math.PI,time*Math.PI/12):['turn','mixed'].includes(name)?-.35*Math.sin(time*.55):0;
  const pitch=name==='turn'?.12*Math.sin(time*.4):0;
  const translation={forward:[0,0,time*.22],back:[0,0,-time*.22],left:[time*.22,0,0],right:[-time*.22,0,0],diagonal:[-time*.16,0,time*.16]}[name]||[0,0,0];
  return Array.from({length:name==='sparse'?3:24},(_,i)=>{
    const y=1-2*(i+.5)/24,r=Math.sqrt(1-y*y),a=i*2.39996,d=1.4+(i%6)*1.1;
    let p=apply(rotation(angle,pitch),[Math.sin(a)*r*d,y*d,Math.cos(a)*r*d]);
    p=p.map((x,j)=>x+translation[j]);
    if(name==='mixed'&&i<5)p=p.map((x,j)=>x+Math.sin(time*1.8+i+j)*1.2);
    return {slot:i,generation:name==='reuse'?1+Math.floor(time*10):1,p,peak:i<5?.15:.05};
  });
}
