// Compatibility re-exports for existing unit tests; production code imports listener-follow.js.
export {
  ListenerFollow as ToiletFollow,
  listenerBoundsCenter as toiletBoundsCenter,
  listenerTransform as toiletTransform,
} from './listener-follow.js';
