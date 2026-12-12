#pragma once
#include "node.h"
#include "puppet.h"
#include <memory>

namespace PuppetScene {
bool supported(const Node *node);
bool needsScene(const Node *node);
// An ephemeral posed tree. The original tree and pixels remain untouched.
std::unique_ptr<Node> posed(const Node *node, const QString &baseDir = QString());
} // namespace PuppetScene
