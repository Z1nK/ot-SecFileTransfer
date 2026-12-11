#include "dispatch.hpp"

#include "commands/commands.hpp"
#include "password.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iostream>
#include <string_view>

namespace confide::cli {

namespace {

constexpr std::string_view kCommands = R"(Commands:
  login                 ask for the password and save a token for later
                        commands (any command logs in first if needed)
  logout                end the session on the server and delete the token
  send --to USER[@SERVER] [--retention DAYS] [--comment TEXT] PATH...
                        create a transaction, upload the files and folders,
                        commit; reconnects if the connection breaks and
                        continues an upload where it stopped (--retries N)
  recent                print the last recipients of 'send', one per
                        line, most recent first (no server access)
  create --to USER[@SERVER] [--retention DAYS] [--comment TEXT]
                        create an open transaction and print its ID;
                        then add files and commit it in separate steps
  add ID PATH...        upload files and folders into an open transaction
                        (replaces a file with the same path, skips one with
                        the same content, continues a cut-off upload)
  rm ID PATH...         remove files from an open transaction, by their
                        path in the transaction (see 'ftc files ID')
  commit ID             commit an open transaction; no changes after that
  delete ID             delete an open transaction you created, with its files
  retry ID              try again now to forward a transaction you sent to
                        another server (after 'failed' in 'ftc outbox')
  inbox                 list transactions sent to you
  outbox                list transactions you sent
  show ID               show one transaction
  files ID              list the files of a transaction
  get ID [DIR] [--force]
                        download all files of a transaction into DIR
                        (default: current folder)
  config [--get KEY]    show the server, user and CA bundle in use and
                        where each comes from (no server access)
  admin COMMAND ...     server administration, for members of the admin
                        group; run 'ftc admin' for its commands

Run 'ftc COMMAND --help' for the options of a command.

Server, user and CA bundle: command line, else FTC_SERVER / FTC_USER /
FTC_CA_FILE, else ~/.config/ftc/ftc.toml, else /etc/ftc/ftc.toml.
)";

const std::array kAll{
    &kLogin, &kLogout, &kSend, &kRecent, &kCreate, &kAdd, &kRm,
    &kCommit, &kDelete, &kRetry, &kInbox, &kOutbox, &kShow, &kFiles, &kGet, &kConfig,
};

const Command* find(std::string_view name) {
  const auto it = std::ranges::find(kAll, name, &Command::name);
  return it != kAll.end() ? *it : nullptr;
}

// Parses the arguments after the command name. Unknown options are errors
// here; the global options were taken out already.
po::variables_map parse_command(const std::vector<std::string>& args,
                                const po::options_description& desc,
                                const po::positional_options_description& pos) {
  po::variables_map vm;
  po::store(
      po::command_line_parser(args)
          .options(desc)
          .positional(pos)
          .style(po::command_line_style::default_style & ~po::command_line_style::allow_guessing)
          .run(),
      vm);
  po::notify(vm);
  return vm;
}

}  // namespace

void usage(const po::options_description& global) {
  std::cout << "usage: ftc [OPTIONS] COMMAND [ARGS]\n\n" << global << '\n' << kCommands;
}

int run_command(const std::string& command, const std::vector<std::string>& args,
                const Global& global) {
  if (command == "admin") {
    return run_admin(args, global);
  }
  const Command* cmd = find(command);
  if (cmd == nullptr) {
    std::cerr << "ftc: unknown command '" << command << "'\n\n" << kCommands;
    return kExitUsage;
  }
  return run_parsed(*cmd, "ftc " + command, "ftc login", args, global);
}

int run_parsed(const Command& cmd, const std::string& label, std::string_view login_hint,
               const std::vector<std::string>& args, const Global& global) {
  po::options_description desc(std::format("usage: {}{}\n\nOptions", label, cmd.synopsis));
  desc.add_options()("help,h", "show this help");
  po::options_description hidden;
  po::positional_options_description pos;
  if (cmd.options != nullptr) {
    cmd.options(desc, hidden, pos);
  }

  po::options_description all;
  all.add(desc).add(hidden);
  po::variables_map vm;
  try {
    // --help first, so it works without the required arguments.
    if (std::ranges::any_of(args, [](const auto& a) { return a == "-h" || a == "--help"; })) {
      std::cout << desc;
      return kExitOk;
    }
    vm = parse_command(args, all, pos);
  } catch (const po::error& e) {
    std::cerr << label << ": " << e.what() << "\n\n" << desc;
    return kExitUsage;
  }

  if (auto res = cmd.run(global, vm); !res) {
    std::cerr << label << ": " << describe(res.error()) << '\n';
    if (res.error().code == ErrCode::auth && cmd.name != "login" && !can_ask_password()) {
      std::cerr << "ftc: the session may have expired; run '" << login_hint << "'\n";
    }
    return kExitFailed;
  }
  return kExitOk;
}

}  // namespace confide::cli
