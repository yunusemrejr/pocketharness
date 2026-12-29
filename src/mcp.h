// PocketHarness - Model Context Protocol servers behind one `mcp` tool.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "json.h"
#include "provider.h"
#include "tools.h"

namespace pocket {

struct McpConnection;

// The servers of one session. Each starts when it is first needed and then
// stays up, because servers keep state between calls (an open browser page, a
// database transaction).
class McpHub {
public:
    explicit McpHub(std::vector<McpServer> servers);
    ~McpHub();  // ends every server
    McpHub(const McpHub&) = delete;
    McpHub& operator=(const McpHub&) = delete;

    // The one tool definition. It names the servers and nothing else, so the
    // cached prompt prefix is the same whatever they offer, running or not.
    ToolDef tool() const;
    // {server}: what it offers. {server, tool}: that tool in full.
    // {server, tool, args}: call it.
    ToolResult run(ToolEnv& env, const json::Value& args);
    // One line per server for people; starts nothing.
    std::string status() const;
    std::vector<std::string> names() const;

private:
    std::vector<std::unique_ptr<McpConnection>> servers_;
};

// The parameters of `mcp`. `args` is JSON text and not an object: Gemini
// rejects an object schema that does not list its properties.
extern const char* const kMcpParams;

// "name(a: string, b?: integer)" for a tool with this JSON Schema (test seam).
std::string mcpSignature(const std::string& name, const json::Value& inputSchema);

}  // namespace pocket
