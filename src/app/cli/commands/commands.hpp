#pragma once
// The ftc commands. Each one declares its own options and runs against the
// server; dispatch.cpp picks one by name, parses its arguments and runs it.
#include "cli.hpp"
#include <client/outgoing.hpp>

#include <boost/program_options.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace confide::cli {

namespace po = boost::program_options;

struct Command {
  std::string_view name;
  std::string_view synopsis;  // after "ftc NAME" in the usage line

  // Adds the command's options to `desc` (shown in --help) and its
  // positional arguments to `hidden` and `pos`. Null if there are none.
  void (*options)(po::options_description& desc, po::options_description& hidden,
                  po::positional_options_description& pos) = nullptr;

  Result<void> (*run)(const Global& global, const po::variables_map& vm) = nullptr;
};

// commands/auth.cpp
extern const Command kLogin;
extern const Command kLogout;

// commands/send.cpp
extern const Command kSend;
extern const Command kRecent;

// commands/compose.cpp
extern const Command kCreate;
extern const Command kAdd;
extern const Command kRm;
extern const Command kCommit;
extern const Command kDelete;
extern const Command kRetry;

// --to, --retention, --comment of `send` and `create`.
void new_transaction_options(po::options_description& desc);
NewTransaction new_transaction_from(const po::variables_map& vm);

// Prints each file's path as upload_files() stores it (`send` and `add`).
void print_uploaded(const LocalFile& file, bool skipped);

// --retries of `send`, `add` and `commit`, and the RetryOptions it gives:
// each retry is announced on stderr.
void retry_option(po::options_description& desc);
RetryOptions retry_from(const po::variables_map& vm);

// commands/query.cpp
extern const Command kInbox;
extern const Command kOutbox;
extern const Command kShow;
extern const Command kFiles;

// commands/get.cpp
extern const Command kGet;

// commands/config.cpp
extern const Command kConfig;

// commands/admin.cpp: `ftc admin COMMAND ...`, with its own command table.
// `args` are the words after "admin". Returns the exit code.
int run_admin(const std::vector<std::string>& args, const Global& global);

// dispatch.cpp: parses `args` with the options of `cmd` and runs it.
// `label` names it in messages ("ftc send", "ftc admin list"), `login_hint`
// is the command that logs in again. Returns the exit code.
int run_parsed(const Command& cmd, const std::string& label, std::string_view login_hint,
               const std::vector<std::string>& args, const Global& global);

}  // namespace confide::cli
