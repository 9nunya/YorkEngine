#pragma once

#include <memory>

class LSPPlatform;
class WorkspaceFolder;
struct WorkspaceFileResolver;

std::unique_ptr<LSPPlatform> makeYorkPlatform(WorkspaceFileResolver* resolver, WorkspaceFolder* workspace);
