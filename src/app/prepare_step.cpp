// --prepare (prepare_step.h): RecompLauncher's windowless setup step. The same build scripts as the first
// start (tools/make_module.ps1 / .sh), run without a console window or a question; their progress lines
// ("# <step>", "# Compiling N files", "compiled <file>") become "progress <fraction> <text>" lines.
#include "prepare_step.h"

#include "boot.h"
#include "disc.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace prepare {
namespace {

bool g_built = false;  // the game code was compiled on this run (not already there)
std::string g_logPath;

void progress(float fraction, const std::string& text) {
  printf("progress %.2f %s\n", fraction, text.c_str());
  fflush(stdout);
}

// What the scripts print, as progress: steps, then the compile's file count.
struct Progress {
  int total = 0, compiled = 0, shownPercent = -1;
  float fraction = 0.02f;
  std::string step = "Starting";
  FILE* log = nullptr;

  void line(const std::string& l) {
    if (log) fprintf(log, "%s\n", l.c_str()), fflush(log);
    printf("%s\n", l.c_str());
    fflush(stdout);
    if (l.rfind("# ", 0) == 0) {
      step = l.substr(2);
      int n = 0;
      if (sscanf(l.c_str(), "# Compiling %d files", &n) == 1) {
        total = n;
        fraction = 0.1f;
        step = "Compiling the game code";
      } else if (step == "Linking") {
        fraction = 0.97f;
        step = "Linking the game code";
      } else if (fraction < 0.08f) {
        fraction += 0.02f;
      }
      progress(fraction, step);
    } else if (l.rfind("compiled ", 0) == 0 && total > 0) {
      compiled++;
      fraction = 0.1f + 0.85f * (float)compiled / (float)total;
      const int percent = compiled * 100 / total;
      if (percent != shownPercent) {
        shownPercent = percent;
        char text[96];
        snprintf(text, sizeof text, "Compiling the game code (%d of %d)", compiled, total);
        progress(fraction, text);
      }
    }
  }
  void bytes(std::string& pending, const char* data, size_t n) {
    pending.append(data, n);
    for (size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1)) {
      std::string l = pending.substr(0, nl);
      if (!l.empty() && l.back() == '\r') l.pop_back();
      line(l);
    }
  }
};

std::filesystem::path programDir() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  return std::filesystem::path(std::wstring(buf, n)).parent_path();
#else
  std::error_code ec;
  return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
}

#ifdef _WIN32
std::wstring widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
  return w;
}

// A PowerShell single-quoted string.
std::wstring psQuote(const std::wstring& s) {
  std::wstring q = L"'";
  for (wchar_t c : s) q += c == L'\'' ? std::wstring(L"''") : std::wstring(1, c);
  return q + L"'";
}
#endif

// The build (tools/make_module.*), its output read line by line. True when it succeeded.
bool runBuild(const std::string& dolPath, const std::string& outPath) {
  const std::filesystem::path root = programDir();
  const std::string work = dolPath.substr(0, dolPath.find_last_of("/\\"));  // UTF-8, like dolPath
  Progress p;
  g_logPath = work + "/build.log";
  p.log = fopen(g_logPath.c_str(), "w");
  progress(0.02f, "Preparing to compile the game code");
  bool ok = false;
#ifdef _WIN32
  const std::filesystem::path script = root / "tools" / "make_module.ps1";
  if (!std::filesystem::exists(script)) {
    printf("The setup files (tools\\make_module.ps1) are missing next to ToadstoolReTour.exe. Install the game again.\n");
    if (p.log) fclose(p.log);
    return false;
  }
  std::wstring cmd = L"powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"& " +
                     psQuote(script.wstring()) + L" -Dol " + psQuote(widen(dolPath)) + L" -Out " + psQuote(widen(outPath)) +
                     L" -Work " + psQuote(widen(work)) + L"; exit $LASTEXITCODE\"";
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE readEnd = nullptr, writeEnd = nullptr;
  if (!CreatePipe(&readEnd, &writeEnd, &sa, 0)) return false;
  SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = nul;
  si.hStdOutput = writeEnd;
  si.hStdError = writeEnd;
  PROCESS_INFORMATION pi{};
  const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                      root.wstring().c_str(), &si, &pi);
  CloseHandle(writeEnd);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!started) {
    CloseHandle(readEnd);
    printf("Could not start PowerShell to compile the game code.\n");
    if (p.log) fclose(p.log);
    return false;
  }
  std::string pending;
  char buf[4096];
  DWORD n = 0;
  while (ReadFile(readEnd, buf, sizeof buf, &n, nullptr) && n > 0) p.bytes(pending, buf, n);
  if (!pending.empty()) p.line(pending);
  CloseHandle(readEnd);
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  ok = code == 0;
#else
  const std::filesystem::path script = root / "tools" / "make_module.sh";
  if (!std::filesystem::exists(script)) {
    printf("The setup files (tools/make_module.sh) are missing next to ToadstoolReTour. Install the game again.\n");
    if (p.log) fclose(p.log);
    return false;
  }
  int fds[2];
  if (pipe(fds) != 0) return false;
  const std::string scriptPath = script.string();
  pid_t pid = fork();
  if (pid == 0) {
    dup2(fds[1], 1);
    dup2(fds[1], 2);
    close(fds[0]);
    close(fds[1]);
    if (chdir(root.c_str()) != 0) _exit(127);
    execlp("sh", "sh", scriptPath.c_str(), dolPath.c_str(), outPath.c_str(), work.c_str(), (char*)nullptr);
    _exit(127);
  }
  close(fds[1]);
  if (pid < 0) {
    close(fds[0]);
    printf("Could not start the compile (tools/make_module.sh).\n");
    if (p.log) fclose(p.log);
    return false;
  }
  std::string pending;
  char buf[4096];
  for (ssize_t n; (n = read(fds[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR);)
    if (n > 0) p.bytes(pending, buf, (size_t)n);
  if (!pending.empty()) p.line(pending);
  close(fds[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
  if (p.log) fclose(p.log);
  return ok;
}

bool buildModule(const std::string& dolPath, const std::string& outPath) {
  g_built = true;
  if (runBuild(dolPath, outPath)) return true;
  printf("Compiling the game code failed. The full output is in %s.\n", g_logPath.c_str());
  return false;
}

void showError(const std::string& msg) {
  std::string one = msg;
  for (char& c : one)
    if (c == '\n') c = ' ';
  printf("%s\n", one.c_str());
  fflush(stdout);
}

}  // namespace

bool requested(int argc, char** argv) {
  for (int i = 1; i < argc; i++)
    if (!strcmp(argv[i], "--prepare")) return true;
  return false;
}

int run(int argc, char** argv, const std::string& userDir) {
  std::string discPath;
  for (int i = 1; i < argc; i++)
    if (!strcmp(argv[i], "--disc") && i + 1 < argc) discPath = argv[++i];
  progress(0.0f, "Checking your disc");
  // The launcher reopens the disc row with this reason (wrong-input <input id> <reason>).
  if (discPath.empty()) {
    printf("wrong-input game No disc image was given (--disc <path>).\n");
    return 2;
  }
  {
    Disc disc;
    if (!disc.open(discPath)) {
      printf("wrong-input game This file cannot be read as a GameCube disc image (.iso, .rvz, .gcm, .wia, .ciso, .gcz).\n");
      return 2;
    }
    if (disc.gameId() != "GFTE01") {
      printf("wrong-input game This is not Mario Golf: Toadstool Tour (USA): its game ID is %s, the USA disc is GFTE01.\n",
             disc.gameId().c_str());
      return 2;
    }
  }
  const std::filesystem::path ready = std::filesystem::u8path(userDir + "/game_code.ready");
  std::error_code ec;
  std::filesystem::remove(ready, ec);  // a build cut short must never look finished

  guest::BootOptions boot;
  boot.findByName = false;
  boot.showError = showError;
  boot.buildModule = buildModule;
  boot.userDir = userDir;
  if (!guest::bootFromArgs(argc, argv, &boot)) return 1;  // it printed why
  std::ofstream(ready, std::ios::binary) << "ready\n";
  if (g_built) progress(1.0f, "The game code is compiled");
  else printf("progress 1 Already built\n");  // the exact line the launcher looks for
  fflush(stdout);
  return 0;
}

}  // namespace prepare
