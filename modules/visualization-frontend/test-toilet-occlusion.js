import assert from 'node:assert/strict';
import {prepareListenerOccluders,coveredListenerLine} from './listener-occlusion.js';
import {projectViewPoint} from './view-camera.js';
import {listenerLines,listenerFaces} from './assets/toilet-wire.js';
import {ListenerFollow,listenerBoundsCenter,listenerTransform} from './listener-follow.js';

const view={yaw:0,tilt:0,zoom:1},project=p=>projectViewPoint(p,view,1);
const face=[[-.5,-.5,.3],[.5,-.5,.3],[0,.5,.3]];
const front=prepareListenerOccluders([face],p=>p,project);
assert(coveredListenerLine([-.1,0,0],[.1,0,0],front,project),'near triangle darkens an edge behind it');
assert(!coveredListenerLine([-.1,0,.5],[.1,0,.5],front,project),'foreground edge stays bright');
const pose=listenerTransform(listenerBoundsCenter(listenerLines),new ListenerFollow(),.2);
for(const yaw of [0,Math.PI,-Math.PI/2]){
  view.yaw=yaw;
  const occluders=prepareListenerOccluders(listenerFaces,pose,project);
  const hidden=listenerLines.filter(([a,b])=>coveredListenerLine(pose(a),pose(b),occluders,project)).length;
  assert(hidden>10&&hidden<listenerLines.length-10,'the real mesh retains both bright and dark edges');
}
console.log('toilet occlusion tests passed');
