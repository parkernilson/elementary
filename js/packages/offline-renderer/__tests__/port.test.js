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

test('state after a port survives a new input', async function() {
  let core = await makeRenderer();

  let graph = (channel) => el.seq2(
    {seq: [1, 2, 3, 4], hold: true},
    el.port({name: 'clock'}, el.in({channel})),
    0,
  );

  // Get past the fade-in, then take two steps
  await core.render(graph(0));
  processBlocks(core, 100, 0, 0);
  processBlocks(core, 1, 1, 0);
  processBlocks(core, 1, 0, 0);

  let before = processBlocks(core, 1, 1, 0)[31];
  let stats = await core.render(graph(1));

  // Only the new clock is created
  expect(stats.nodesAdded).toBe(1);
  expect(processBlocks(core, 1, 0, 0)[31]).toBe(before);
  expect(processBlocks(core, 1, 0, 1)[31]).toBe(before + 1);
});

test('smoothing prevents a jump when the input changes', async function() {
  let core = await makeRenderer();
  let graph = (channel, smoothMs) => el.port({name: 'p', smoothMs}, el.in({channel}));

  await core.render(graph(0, 5));
  processBlocks(core, 100, 1, -1);

  let stats = await core.render(graph(1, 5));
  expect(stats.nodesAdded).toBe(1);
  expect(stats.edgesAdded).toBe(0);

  // 5ms is about 220 samples
  let out = processBlocks(core, 10, 1, -1);
  expect(out[0]).toBeCloseTo(1);
  expect(out[110]).toBeCloseTo(0, 1);
  expect(out[319]).toBe(-1);

  // The time can change without a new port
  expect((await core.render(graph(1, 0))).nodesAdded).toBe(0);
  await core.render(graph(0, 0));
  expect(Array.from(processBlocks(core, 1, 1, -1))).toEqual(new Array(32).fill(1));
});

test('gc releases the old input of a port', async function() {
  let core = await makeRenderer();
  let graph = (channel) => el.port({name: 'p'}, el.in({channel}));

  await core.render(graph(0));
  processBlocks(core, 100, 0, 0);
  await core.render(graph(1));
  processBlocks(core, 1, 0, 0);
  expect((await core.gc()).length).toBe(1);

  // And it can come back
  await core.render(graph(0));
  expect(Array.from(processBlocks(core, 1, 1, 0))).toEqual(new Array(32).fill(1));
});

test('ports with the same name and different inputs are rejected', async function() {
  let core = await makeRenderer();
  let port = (channel) => el.port({name: 'p'}, el.in({channel}));

  await core.render(port(0));
  processBlocks(core, 100, 0, 0);

  await expect(core.render(el.add(port(0), port(1)))).rejects.toThrow('same name');
  await expect(core.render(el.port({name: 'p'}, el.mul(2, port(0))))).rejects.toThrow('same name');

  // The parents of these ports hash the same
  await expect(core.render(el.add(el.sin(port(0)), el.sin(port(1))))).rejects.toThrow('same name');

  // The previous graph keeps playing, and rendering still works
  expect(Array.from(processBlocks(core, 1, 1, 0))).toEqual(new Array(32).fill(1));
  await core.render(port(1));
  expect(Array.from(processBlocks(core, 1, 0, 2))).toEqual(new Array(32).fill(2));
});
