#pragma once

#include "JSON.h"
#include "Types.h"

/**
 * Structural node hashes in the elementary audio graph is done using the FNV-1a non-cryptographic hashing algorithm.
 */
namespace elem::HashUtils {
    static constexpr NodeId kFnvOffsetBasis = 0x811c9dc5;

    static NodeId mixNumber(const NodeId seed, const NodeId n) {
        // TODO: This overflows a signed int, which is undefined behavior
        // https://github.com/parkernilson/elementary/issues/10
        // Found in https://github.com/parkernilson/elementary/pull/6
        return (seed ^ n) * 0x01000193;
    }

    static NodeId hashString(const NodeId seed, std::string const &s) {
        NodeId r = seed;

        for (char c: s) {
            r = mixNumber(r, c);
        }

        return r;
    }

    static NodeId hashProps(NodeId seed, js::Object const &props) {
        if (auto const it = props.find("key"); it != props.end() && it->second.isString()) {
            return hashString(seed, it->second);
        }

        return hashString(seed, js::serialize(js::Value(props)));
    }

    static NodeId finalizeHash(const NodeId n) {
        return n & 0x7fffffff;
    }

    // A port keeps its hash when its input changes, see elem::lib::port
    static bool hashIncludesChildren(std::string const &kind) {
        return kind != "port";
    }

    // Hashes a node without its children
    static NodeId hashKindAndProps(std::string const &kind, const js::Object &props) {
        return hashProps(hashString(kFnvOffsetBasis, kind), props);
    }

    // Completes a node's hash with those of its children
    static NodeId hashNode(NodeId r, const std::vector<NodeId> &children) {
        for (const auto child: children) {
            r = mixNumber(r, child);
        }
        // TODO: Why do we use signed int but ensure it's always positive with finalHash?
        return finalizeHash(r);
    }
}

