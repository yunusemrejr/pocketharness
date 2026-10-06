// Compare the previous BM25 algorithm with query-only counts on one fixed
// synthetic corpus. Separate processes keep peak RSS measurements meaningful.
#include <sys/resource.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>

#include "brain.h"
#include "json.h"

using namespace pocket;

static std::vector<double> previousBm25(const std::vector<std::string>& docs, std::string_view query) {
    std::vector<std::vector<std::string>> tokens;
    std::map<std::string, int> df;
    double average = 0;
    for (const auto& document : docs) {
        tokens.push_back(words(document));
        average += (double)tokens.back().size();
        for (const auto& word : std::set<std::string>(tokens.back().begin(), tokens.back().end())) ++df[word];
    }
    double count = (double)docs.size();
    average = count > 0 ? std::max(1.0, average / count) : 1;
    std::vector<double> scores(docs.size(), 0);
    auto queryWords = words(query);
    std::set<std::string> terms(queryWords.begin(), queryWords.end());
    for (size_t i = 0; i < docs.size(); ++i) {
        std::map<std::string, int> tf;
        for (const auto& word : tokens[i]) ++tf[word];
        double length = (double)tokens[i].size();
        for (const auto& term : terms) {
            auto found = tf.find(term);
            if (found == tf.end()) continue;
            double idf = std::log((count - df[term] + 0.5) / (df[term] + 0.5) + 1);
            double frequency = found->second;
            scores[i] += idf * frequency * 2.2 / (frequency + 1.2 * (0.25 + 0.75 * length / average));
        }
    }
    return scores;
}

int main(int argc, char** argv) {
    if (argc != 2 || (std::string(argv[1]) != "--baseline" && std::string(argv[1]) != "--optimized")) {
        fprintf(stderr, "usage: benchmark_retrieval --baseline|--optimized\n");
        return 1;
    }
    bool baseline = std::string(argv[1]) == "--baseline";
    std::vector<std::string> documents;
    size_t bytes = 0;
    for (int i = 0; i < 4096; ++i) {
        std::string document = "src/module" + std::to_string(i) + ".cpp\n";
        for (int word = 0; word < 160; ++word) document += "symbol" + std::to_string((i * 17 + word * 31) % 20000) + " ";
        if (i % 3 == 0) document += "authentication migration contract ";
        if (i % 7 == 0) document += "migration migration validation ";
        bytes += document.size();
        documents.push_back(std::move(document));
    }
    std::vector<double> elapsed;
    std::vector<double> scores;
    for (int run = 0; run < 5; ++run) {
        auto start = std::chrono::steady_clock::now();
        scores = baseline ? previousBm25(documents, "authentication migration validation") :
                            bm25(documents, "authentication migration validation");
        elapsed.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::sort(elapsed.begin(), elapsed.end());
    // Hash every score's round-trip representation, not just a coarse average.
    uint64_t hash = 14695981039346656037ULL;
    for (double score : scores) {
        char text[64];
        snprintf(text, sizeof text, "%.17g;", score);
        for (const char* p = text; *p; ++p) { hash ^= (unsigned char)*p; hash *= 1099511628211ULL; }
    }
    char checksum[32];
    snprintf(checksum, sizeof checksum, "%016llx", (unsigned long long)hash);
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 1;
    printf("%s\n", json::stringify(json::Object{{"method", baseline ? "previous" : "query_counts"},
           {"documents", (long)documents.size()}, {"input_bytes", (long)bytes}, {"samples", 5},
           {"median_ms", elapsed[2]}, {"max_ms", elapsed.back()}, {"peak_rss_kib", usage.ru_maxrss},
           {"score_hash", checksum}}).c_str());
    return 0;
}
