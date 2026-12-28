#include <yaml-cpp/yaml.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <set>
#include <system_error>

namespace fs = std::filesystem;

// 在独立进程中运行分类程序，只向它传入自己的配置文件路径。
static pid_t start_classifier(const fs::path &program, const fs::path &config, const sigset_t &signals) {
    const pid_t pid = fork();    // 分类子进程的 PID
    if (pid < 0)
        throw std::system_error(errno, std::generic_category(), "fork");
    if (pid == 0) {
        sigprocmask(SIG_UNBLOCK, &signals, nullptr);
        execl(program.c_str(), program.c_str(), config.c_str(), nullptr);
        std::perror(program.c_str());
        _exit(1);
    }
    return pid;
}

// 按配置启动各模块，回收已退出的子进程，并在停止时通知其余模块清理资源。
int main(int argc, char **argv) {
    std::set<pid_t> children;    // 仍在运行的分类程序
    int result = 0;              // 公共入口的退出状态
    sigset_t signals;            // 统一接收停止信号和子进程退出通知
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGCHLD);
    sigprocmask(SIG_BLOCK, &signals, nullptr);

    try {
        const fs::path path = argc > 1 ? argv[1] : "config/classifier.yaml";    // 入口配置
        const auto bin = fs::read_symlink("/proc/self/exe").parent_path();      // 程序目录
        const auto modules = YAML::LoadFile(path.string())["classifiers"];      // 待启动的模块
        for (const auto &module : modules) {
            const auto program = bin / module["program"].as<std::string>();                 // 可执行文件
            const auto config = path.parent_path() / module["config"].as<std::string>();    // 模块配置
            children.insert(start_classifier(program, config, signals));
        }

        while (!children.empty()) {
            int event;    // 收到的信号
            sigwait(&signals, &event);
            if (event != SIGCHLD)
                break;

            int status;    // 子进程的退出状态
            pid_t pid;     // 已退出的子进程
            while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
                children.erase(pid);
                if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
                    result = 1;
            }
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        result = 1;
    }

    for (pid_t pid : children)
        kill(pid, SIGTERM);
    for (pid_t pid : children)
        waitpid(pid, nullptr, 0);
    return result;
}
