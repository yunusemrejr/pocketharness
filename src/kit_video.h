// Deterministic local HTML frames and video. Optional Chrome/FFmpeg executables;
// no browser SDK, network debugging port, Node runtime, or linked media library.
#pragma once
#include <string>
#include <vector>
namespace pocket {
int kitVideo(const std::vector<std::string>& args);
int kitFrame(const std::vector<std::string>& args);
int kitVcheck(const std::vector<std::string>& args);  // mechanical faults in a finished video
// Environment that makes Chrome keep its temporary files in `folder`: when it is
// stopped it leaves a socket behind. Empty, to inherit ours, where the path would
// be too long for a socket address.
std::vector<std::string> chromeEnv(const std::string& folder);
}
