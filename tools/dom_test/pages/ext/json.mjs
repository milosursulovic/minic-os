import data from './data.json' with { type: 'json' };
log('json ' + data.list.join('+') + ' ' + data.name);
