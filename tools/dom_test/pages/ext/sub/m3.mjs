import { add } from '../m2.mjs';
export const three = add(1, 2);
export default 'def';
log('m3 strict=' + (function () { return this === undefined; })());
