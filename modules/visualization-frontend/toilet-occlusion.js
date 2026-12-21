// Compatibility re-exports for existing unit tests; production code imports listener-occlusion.js.
export {
  prepareListenerOccluders as prepareToiletOccluders,
  coveredListenerLine as coveredToiletLine,
} from './listener-occlusion.js';
