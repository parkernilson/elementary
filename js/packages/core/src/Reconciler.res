// External interface for ES6 Map
module Map = {
  type t<'a, 'b>

  @new external make: unit => t<'a, 'b> = "Map"

  @send external has: (t<'a, 'b>, 'a) => bool = "has"
  @send external get: (t<'a, 'b>, 'a) => 'b = "get"
  @send external delete: (t<'a, 'b>, 'a) => () = "delete"
  @send external set: (t<'a, 'b>, 'a, 'b) => () = "set"
  @send external values: (t<'a, 'b>) => Js.Array2.array_like<'b> = "values"

  let valuesArray = (m: t<'a, 'b>): array<'b> => {
    Js.Array2.from(values(m))
  }
}

// External interface for the RendererDelegate instance that we receive in renderWithDelegate
module RenderDelegate = {
  type t

  // Maps hashes to node objects
  @send external getNodeMap: t => Map.t<int, NodeRepr.shallow> = "getNodeMap"

  @send external getActiveRoots: t => array<int> = "getActiveRoots"

  @send external createNode: (t, int, string) => () = "createNode"
  @send external deleteNode: (t, int) => () = "deleteNode"
  @send external appendChild: (t, int, int, int) => () = "appendChild"
  @send external setChild: (t, int, int, int) => () = "setChild"
  @send external setProperty: (t, int, string, 'a) => () = "setProperty"
  @send external activateRoots: (t, array<int>) => () = "activateRoots"
  @send external commitUpdates: t => () = "commitUpdates"
}

let mount = (delegate: RenderDelegate.t, node: NodeRepr.t) => {
  let nodeMap = RenderDelegate.getNodeMap(delegate)
  let isPort = !HashUtils.hashIncludesChildren(node.kind)

  if !Map.has(nodeMap, node.hash) {
    RenderDelegate.createNode(delegate, node.hash, node.kind)
    HashUtils.updateNodeProps(delegate, node.hash, Js.Obj.empty(), node.props)

    if !isPort {
      Belt.List.forEach(node.children, child => {
        RenderDelegate.appendChild(delegate, node.hash, child.hash, child.outputChannel)
      })
    }

    Map.set(nodeMap, node.hash, NodeRepr.shallowCopy(node))
  } else {
    let existing = Map.get(nodeMap, node.hash)
    HashUtils.updateNodeProps(delegate, existing.hash, existing.props, node.props)
  }

  // A port's input can change without its hash changing, so always send it. The engine
  // ignores an input that is already connected.
  if isPort {
    Belt.List.forEach(node.children, child => {
      RenderDelegate.setChild(delegate, node.hash, child.hash, child.outputChannel)
    })
  }
}

// Whether two nodes with the same hash have the same children, which can only fail for ports
let hasSamePortInput = (a: NodeRepr.t, b: NodeRepr.t): bool => {
  HashUtils.hashIncludesChildren(a.kind) ||
  Belt.List.eq(a.children, b.children, (x, y) =>
    x.hash === y.hash && x.outputChannel === y.outputChannel
  )
}

// Collects each distinct node in the graph, in pre-order
let rec collect = (nodes: Map.t<int, NodeRepr.t>, ns: list<NodeRepr.t>) => {
  switch ns {
  | list{} => ()
  | list{n, ...rest} if Map.has(nodes, n.hash) => {
      if !hasSamePortInput(Map.get(nodes, n.hash), n) {
        Js.Exn.raiseError("Two ports have the same name but different inputs")
      }

      collect(nodes, rest)
    }
  | list{n, ...rest} => {
      Map.set(nodes, n.hash, n)
      collect(nodes, Belt.List.concat(n.children, rest))
    }
  }
}

@genType
let renderWithDelegate = (delegate, graphs, rootFadeInMs, rootFadeOutMs) => {
  let nodes = Map.make()
  let roots = Belt.List.mapWithIndex(Belt.List.fromArray(graphs), (i, g) => {
    NodeRepr.create("root", {"channel": i, "fadeInMs": rootFadeInMs, "fadeOutMs": rootFadeOutMs}, [g])
  })

  // Every node in the graph is hashed at the time it's created, which means that we can
  // perform our reconciliation here in a pre-order fashion as long as the RenderDelegate makes
  // sure to deliver all createNode instructions before it delivers any appendChild or setChild
  // instructions.
  //
  // Pushing that requirement off to the RenderDelegate drastically simplifies this
  // graph traversal step.
  //
  // We collect the whole graph before mounting any of it, so that an invalid graph changes
  // nothing.
  collect(nodes, roots)
  Belt.Array.forEach(Map.valuesArray(nodes), n => mount(delegate, n))

  RenderDelegate.activateRoots(delegate, Belt.List.toArray(Belt.List.map(roots, r => r.hash)))
  RenderDelegate.commitUpdates(delegate)
}
