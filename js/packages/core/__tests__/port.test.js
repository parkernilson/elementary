import {
  createNode,
  Renderer,
} from '..';

const SET_PORT_INPUT = 6;

const input = (channel) => createNode('in', {channel}, []);
const port = (name, x) => createNode('port', {name, key: name}, [x]);

// Renders a graph and returns the port inputs that were sent, as [port, child, channel]
async function portInputs(core, ...graph) {
  const {result} = await core.render(...graph);
  return result.batch.filter(([type]) => type === SET_PORT_INPUT).map(([type, ...rest]) => rest);
}

const makeRenderer = () => new Renderer((batch) => ({success: true, batch}));

test('the input of a port is sent only when it changes', async function() {
  const core = makeRenderer();
  const p = port('p', input(0)).hash;

  expect(await portInputs(core, port('p', input(0)))).toEqual([[p, input(0).hash, 0]]);
  expect(await portInputs(core, port('p', input(0)))).toEqual([]);

  expect(await portInputs(core, port('p', input(1)))).toEqual([[p, input(1).hash, 0]]);
  expect(await portInputs(core, port('p', input(1)))).toEqual([]);

  // Another output of the same node is a different input
  const secondOutput = {...input(1), outputChannel: 1};
  expect(await portInputs(core, port('p', secondOutput))).toEqual([[p, input(1).hash, 1]]);

  // Only the port that changed
  await portInputs(core, port('p', input(0)), port('q', input(0)));
  expect(await portInputs(core, port('p', input(0)), port('q', input(1)))).toEqual([
    [port('q', input(1)).hash, input(1).hash, 0],
  ]);
});

test('the input of a port is sent again after the engine collects it', async function() {
  const core = makeRenderer();
  const graph = port('p', input(0));
  const sent = [[graph.hash, input(0).hash, 0]];

  await core.render(graph);
  core.prune([input(0).hash]);
  expect(await portInputs(core, graph)).toEqual(sent);

  core.prune([graph.hash]);
  expect(await portInputs(core, graph)).toEqual(sent);

  core.prune([input(1).hash]);
  expect(await portInputs(core, graph)).toEqual([]);
});

test('the input of a port is sent again after a failed render', async function() {
  let respond;
  const core = new Renderer((batch) => respond(batch));
  const succeed = (batch) => ({success: true, batch});
  const graph = port('p', input(0));
  const sent = [[graph.hash, input(0).hash, 0]];

  respond = (batch) => ({success: false, batch});
  await core.render(graph);
  respond = succeed;
  expect(await portInputs(core, graph)).toEqual(sent);

  respond = () => Promise.reject(new Error('lost'));
  await expect(core.render(graph)).rejects.toThrow('lost');
  respond = succeed;
  expect(await portInputs(core, graph)).toEqual(sent);
  expect(await portInputs(core, graph)).toEqual([]);
});
