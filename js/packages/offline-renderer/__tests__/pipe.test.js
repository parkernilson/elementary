import OfflineRenderer from '..';
import { el } from '@elemaudio/core';


async function makeRenderer() {
  let core = new OfflineRenderer();

  await core.initialize({
    numInputChannels: 2,
    numOutputChannels: 1,
    blockSize: 32,
  });

  return core;
}

function processBlocks(core, numBlocks, in0, in1) {
  let inps = [
    new Float32Array(32 * numBlocks).fill(in0),
    new Float32Array(32 * numBlocks).fill(in1),
  ];
  let outs = [new Float32Array(32 * numBlocks)];

  core.process(inps, outs);
  return outs[0];
}

test('pipeIn reads the same block as pipeOut', async function() {
  let core = await makeRenderer();

  await core.render(
    el.add(
      el.pipeOut({name: 'test'}, el.in({channel: 0})),
      el.pipeIn({name: 'test'}),
    ),
  );

  // Get past the fade-in
  processBlocks(core, 100, 0, 0);

  // The very first block already has the new input
  expect(Array.from(processBlocks(core, 1, 1, 0))).toEqual(new Array(32).fill(1));
  expect(Array.from(processBlocks(core, 1, 2, 0))).toEqual(new Array(32).fill(2));
});

test('state after pipeIn survives a new source', async function() {
  let core = await makeRenderer();

  let graph = (channel) => el.add(
    el.pipeOut({name: 'clock'}, el.in({channel})),
    el.seq2({seq: [1, 2, 3, 4], hold: true}, el.pipeIn({name: 'clock'}), 0),
  );

  await core.render(graph(0));
  processBlocks(core, 100, 0, 0);
  processBlocks(core, 1, 1, 0);
  processBlocks(core, 1, 0, 0);

  let before = processBlocks(core, 1, 1, 0)[31];

  await core.render(graph(1));
  processBlocks(core, 100, 0, 0);
  expect(processBlocks(core, 1, 0, 0)[31]).toBe(before);
  expect(processBlocks(core, 1, 0, 1)[31]).toBe(before + 1);
});

test('pipes that form a loop are rejected', async function() {
  let core = await makeRenderer();

  await core.render(el.in({channel: 0}));
  processBlocks(core, 100, 0, 0);

  await expect(core.render(
    el.pipeOut({name: 'test'}, el.add(el.in({channel: 0}), el.pipeIn({name: 'test'}))),
  )).rejects.toMatchObject({success: false});

  // The previous graph keeps playing
  expect(Array.from(processBlocks(core, 1, 1, 0))).toEqual(new Array(32).fill(1));
});

test('a rejected graph is still rejected or fixed on the next render', async function() {
  let core = await makeRenderer();

  let graph = (name) => el.add(
    el.pipeOut({name: 'a'}, el.pipeIn({key: 'k', name})),
    el.pipeOut({name: 'b'}, el.in({channel: 0})),
    el.pipeIn({name: 'a'}),
  );

  await expect(core.render(graph('a'))).rejects.toMatchObject({success: false});
  await expect(core.render(graph('a'))).rejects.toMatchObject({success: false});

  // This only changes a property, so the roots are the same
  await core.render(graph('b'));
  processBlocks(core, 100, 0, 0);
  expect(Array.from(processBlocks(core, 1, 1, 0))).toEqual(new Array(32).fill(1));
});
