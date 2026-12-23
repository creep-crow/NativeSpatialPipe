import {hasMessage,t} from './i18n.js';

function addClass(element, token){
  if(!element||!token)return;
  if(element.classList){
    element.classList.add(token);
    return;
  }
  const parts=String(element.className||'').split(/\s+/).filter(Boolean);
  if(!parts.includes(token)){
    parts.push(token);
    element.className=parts.join(' ');
  }
}

function toggleClass(element, token, force){
  if(!element||!token)return;
  if(element.classList){
    element.classList.toggle(token, Boolean(force));
    return;
  }
  const parts=String(element.className||'').split(/\s+/).filter(Boolean);
  const index=parts.indexOf(token);
  if(force&&index===-1)parts.push(token);
  else if(!force&&index!==-1)parts.splice(index, 1);
  element.className=parts.join(' ');
}

export function visuallyHideLabel(container){
  const span=container?.querySelector?.('span')??container;
  if(!span)return null;
  span.hidden=false;
  addClass(span, 'sr-only');
  return span;
}

export function syncToggleButton(button, pressed, activeClass=''){
  if(!button)return;
  const isPressed=Boolean(pressed);
  if(activeClass)toggleClass(button, activeClass, isPressed);
  button.setAttribute('aria-pressed', String(isPressed));
}

export function syncToggleGroup(buttons, isPressed, activeClass=''){
  if(!buttons)return;
  for(const button of buttons){
    if(!button)continue;
    const pressed=typeof isPressed==='function'?isPressed(button):button===isPressed;
    syncToggleButton(button, pressed, activeClass);
  }
}

export function ensureStatusRegion(element){
  if(!element)return null;
  element.setAttribute('role', 'status');
  element.setAttribute('aria-live', 'polite');
  return element;
}

export function announceStatus(element, text='', params={}){
  if(!element)return '';
  ensureStatusRegion(element);
  const resolved=text?(hasMessage(text)?t(text,params):String(text)):'';
  element.textContent=resolved;
  return resolved;
}
