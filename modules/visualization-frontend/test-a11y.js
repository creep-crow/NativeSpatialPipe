import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {visuallyHideLabel,syncToggleButton,syncToggleGroup,ensureStatusRegion,announceStatus} from './a11y.js';

// Mock-DOM element without classList (mirrors test-configuration-page.js).
class MockElement {
  constructor(tag='div'){
    this.tag=tag;
    this.children=[];
    this.hidden=false;
    this.attrs={};
    this.textContent='';
  }
  append(...children){this.children.push(...children);}
  setAttribute(key,value){this.attrs[key]=value;}
  querySelector(selector){
    for(const child of this.children){
      if(child.tag===selector)return child;
      const nested=child.querySelector(selector);
      if(nested)return nested;
    }
    return null;
  }
}

// Browser-like element with classList.
class ClassListElement {
  constructor(){
    this.hidden=false;
    this.attrs={};
    this.textContent='';
    this._classes=new Set();
    this.classList={
      add:token=>this._classes.add(token),
      toggle:(token,force)=>{
        const next=force===undefined?!this._classes.has(token):Boolean(force);
        if(next)this._classes.add(token);
        else this._classes.delete(token);
        return next;
      },
      contains:token=>this._classes.has(token),
    };
  }
  setAttribute(key,value){this.attrs[key]=value;}
}

// 1. visuallyHideLabel works on mock DOM without classList and clears hidden.
const cell=new MockElement('td');
const span=new MockElement('span');
span.hidden=true;
cell.append(span);
assert.equal(visuallyHideLabel(cell),span);
assert.equal(span.hidden,false);
assert.equal(span.className,'sr-only');
visuallyHideLabel(cell);
assert.equal(span.className,'sr-only');

// 2. visuallyHideLabel works on classList elements.
const realSpan=new ClassListElement();
realSpan.hidden=true;
visuallyHideLabel(realSpan);
assert.equal(realSpan.hidden,false);
assert.equal(realSpan.classList.contains('sr-only'),true);

// 3. syncToggleButton and syncToggleGroup work on both mock DOM and classList DOM.
const mockA=new MockElement('button');
const mockB=new MockElement('button');
syncToggleGroup([mockA,mockB],button=>button===mockA,'active');
assert.equal(mockA.className,'active');
assert.equal(mockA.attrs['aria-pressed'],'true');
assert.equal(mockB.className,'');
assert.equal(mockB.attrs['aria-pressed'],'false');

syncToggleGroup([mockA,mockB],mockB,'active');
assert.equal(mockA.className,'');
assert.equal(mockA.attrs['aria-pressed'],'false');
assert.equal(mockB.className,'active');
assert.equal(mockB.attrs['aria-pressed'],'true');

const realBtn=new ClassListElement();
syncToggleButton(realBtn,true,'selected');
assert.equal(realBtn.classList.contains('selected'),true);
assert.equal(realBtn.attrs['aria-pressed'],'true');
syncToggleButton(realBtn,false,'selected');
assert.equal(realBtn.classList.contains('selected'),false);
assert.equal(realBtn.attrs['aria-pressed'],'false');

// 4. ensureStatusRegion and announceStatus apply role="status", aria-live="polite", and synchronous translation.
const statusEl=new MockElement('div');
ensureStatusRegion(statusEl);
assert.equal(statusEl.attrs.role,'status');
assert.equal(statusEl.attrs['aria-live'],'polite');

const announced=announceStatus(statusEl,'app.pausedBadge');
assert.equal(announced,'View paused · Data reception continues');
assert.equal(statusEl.textContent,'View paused · Data reception continues');

assert.equal(announceStatus(statusEl,''),'');
assert.equal(statusEl.textContent,'');

// 5. Static HTML & CSS contract checks.
const indexHtml=readFileSync(new URL('./index.html',import.meta.url),'utf8');
const configHtml=readFileSync(new URL('./configuration.html',import.meta.url),'utf8');
const styleCss=readFileSync(new URL('./style.css',import.meta.url),'utf8');
const configCss=readFileSync(new URL('./configuration.css',import.meta.url),'utf8');

function extractMediaBlock(css,header){
  const start=css.indexOf(header);
  if(start===-1)return null;
  const open=css.indexOf('{',start);
  if(open===-1)return null;
  let depth=0;
  for(let i=open;i<css.length;i+=1){
    if(css[i]==='{')depth+=1;
    else if(css[i]==='}'){
      depth-=1;
      if(depth===0)return css.slice(open+1,i);
    }
  }
  return null;
}

assert.ok(styleCss.includes('.sr-only{'),'style.css defines .sr-only');
assert.doesNotMatch(configCss,/outline\s*:\s*(?:none|0(?:\b|px))/i,'configuration.css must not suppress focus outlines with outline:none or outline:0');
assert.ok(configCss.includes('.configuration :focus-visible{outline:2px solid var(--accent);outline-offset:2px}'),'configuration.css keeps .configuration :focus-visible accent outline');
const configForcedColors=extractMediaBlock(configCss,'@media(forced-colors:active)');
assert.ok(configForcedColors,'configuration.css defines @media(forced-colors:active)');
assert.ok(
  configForcedColors.includes('.configuration :focus-visible,.configuration [aria-invalid=true]:focus-visible{outline:2px solid Highlight;outline-offset:2px}'),
  'configuration.css defines forced-colors :focus-visible Highlight outline for valid and invalid controls',
);
assert.ok(
  configForcedColors.indexOf('.configuration :focus-visible,.configuration [aria-invalid=true]:focus-visible{')>configForcedColors.indexOf('.configuration [aria-invalid=true]{'),
  'forced-colors :focus-visible rule appears after .configuration [aria-invalid=true]',
);
assert.ok(!indexHtml.includes('aria-label="NSp 首页"'),'.brand link omits mismatched aria-label');
assert.ok(indexHtml.includes('data-mode="navigation" aria-pressed="true"'),'navigation mode button has initial aria-pressed="true"');
assert.ok(indexHtml.includes('data-mode="spectrum" aria-pressed="false"'),'spectrum mode button has initial aria-pressed="false"');
assert.ok(indexHtml.includes('data-window="0" class="active" aria-pressed="true"'),'live window button has initial aria-pressed="true"');
assert.ok(indexHtml.includes('data-window="600" aria-pressed="false"'),'10m window button has initial aria-pressed="false"');
assert.ok(indexHtml.includes('data-window="3600" aria-pressed="false"'),'1h window button has initial aria-pressed="false"');
assert.ok(indexHtml.includes('<div id="pausedBadge" role="status" aria-live="polite"></div>'),'#pausedBadge is a persistent polite live region');
assert.ok(configHtml.includes('<span id="dirtyState" role="status" aria-live="polite"></span>'),'#dirtyState is a persistent polite live region');
const presetSelectTag=configHtml.match(/<select\b[^>]*\bid="presetSelect"[^>]*>/);
assert.ok(presetSelectTag,'configuration.html defines #presetSelect');
assert.doesNotMatch(presetSelectTag[0],/\baria-label=/,'#presetSelect omits overriding aria-label so <label for="presetSelect"> names it');
assert.ok(!configHtml.includes('config.preset.selectAria'),'configuration.html omits unused config.preset.selectAria');
const savePresetAsTag=configHtml.match(/<button\b[^>]*\bid="savePresetAs"[^>]*>/);
assert.ok(savePresetAsTag,'configuration.html defines #savePresetAs');
assert.ok(savePresetAsTag[0].includes('aria-expanded="false"'),'#savePresetAs declares initial aria-expanded="false"');
assert.ok(savePresetAsTag[0].includes('aria-controls="savePresetInline"'),'#savePresetAs declares aria-controls="savePresetInline"');

console.log('PASS shared a11y helpers, mock-DOM compatibility, toggle synchronization, live status translation, and HTML/CSS contracts');
