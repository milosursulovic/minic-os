import { add, count } from './m2.mjs';
import * as ns from './sub/m3.mjs';
log('m1 add=' + add(2, 3) + ' count=' + count + ' ns=' + Object.keys(ns).join(',') + ' meta=' + typeof import.meta.url + ' current=' + document.currentScript);
