// Procedural geometric acoustic listener glyph: orientation ring, center
// marker, and forward directional chevron pointing along -Z (listener front).
function buildListenerGlyph(){
  const lines=[],faces=[],coneFaces=[];
  const segments=32,outerR=.17,innerR=.142,yBottom=-.80,yTop=-.748,yMid=(yBottom+yTop)/2;
  const ringPt=(r,y,i)=>{
    const a=i*Math.PI*2/segments;
    return [+(r*Math.sin(a)).toFixed(4),+y.toFixed(4),+(r*Math.cos(a)).toFixed(4)];
  };
  for(let i=0;i<segments;i++){
    const next=(i+1)%segments;
    const ob0=ringPt(outerR,yBottom,i),ob1=ringPt(outerR,yBottom,next);
    const ot0=ringPt(outerR,yTop,i),ot1=ringPt(outerR,yTop,next);
    const ib0=ringPt(innerR,yBottom,i),ib1=ringPt(innerR,yBottom,next);
    const it0=ringPt(innerR,yTop,i),it1=ringPt(innerR,yTop,next);
    lines.push([ot0,ot1],[ob0,ob1],[it0,it1],[ib0,ib1]);
    if(i%4===0)lines.push([ob0,ot0],[it0,ot0]);
    faces.push(
      [ob0,ob1,ot1],[ob0,ot1,ot0],
      [ib0,it1,ib1],[ib0,it0,it1],
      [ot0,ot1,it1],[ot0,it1,it0],
      [ob0,ib1,ob1],[ob0,ib0,ib1],
    );
  }
  // Forward directional chevron / cone pointing toward -Z.
  const tip=[0,yMid,-.335];
  const tipTop=[0,yTop+.006,-.32];
  const leftWing=[-.088,yMid,-.205],rightWing=[.088,yMid,-.205];
  const leftTop=[-.082,yTop,-.208],rightTop=[.082,yTop,-.208];
  const leftBot=[-.082,yBottom,-.208],rightBot=[.082,yBottom,-.208];
  const notchTop=[0,yTop,-.232],notchBot=[0,yBottom,-.232];
  lines.push(
    [tip,leftTop],[tip,rightTop],[tip,leftBot],[tip,rightBot],
    [leftTop,notchTop],[rightTop,notchTop],[leftBot,notchBot],[rightBot,notchBot],
    [leftBot,leftTop],[rightBot,rightTop],[notchBot,notchTop],[tip,tipTop],[tipTop,notchTop],
    [leftWing,tip],[rightWing,tip],
  );
  const chevronTriangles=[
    [tip,leftTop,notchTop],[tip,notchTop,rightTop],
    [tip,notchBot,leftBot],[tip,rightBot,notchBot],
    [tip,leftBot,leftTop],[tip,rightTop,rightBot],
    [leftTop,leftBot,notchBot],[leftTop,notchBot,notchTop],
    [rightTop,notchBot,rightBot],[rightTop,notchTop,notchBot],
  ];
  faces.push(...chevronTriangles);
  coneFaces.push([tip,leftTop,notchTop],[tip,notchTop,rightTop]);
  // Inner center acoustic marker.
  const core=[0,yMid,0],coreR=.028;
  const cPts=[];
  for(let i=0;i<8;i++){
    const a=i*Math.PI/4;
    cPts.push([+(coreR*Math.sin(a)).toFixed(4),+yTop.toFixed(4),+(coreR*Math.cos(a)).toFixed(4)]);
  }
  for(let i=0;i<8;i++)lines.push([cPts[i],cPts[(i+1)%8]]);
  return {lines,faces,coneFaces,core};
}

const glyph=buildListenerGlyph();
export const listenerLines=glyph.lines;
export const listenerFaces=glyph.faces;
export const listenerConeFaces=glyph.coneFaces;
export const listenerCore=glyph.core;
// Compatibility aliases for existing offline tests.
export const toiletLines=listenerLines;
export const toiletFaces=listenerFaces;
