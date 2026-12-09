#include "game_release.hpp"
#include <atomic>
#include <charconv>
#include <fstream>
#include <iostream>
#include <thread>
#include <winrt/base.h>

namespace {
using namespace game;

std::vector<FileEntry> inventory(const fs::path& source, const fs::path& destination) {
    std::vector<FileEntry> files;
    std::array<char, blockSize> bytes{};
    // 递归复制源目录，保留每个文件和子目录相对于软件根目录的位置。
    for (const auto& item : fs::recursive_directory_iterator(source)) {
        checkPath(item.path());
        const auto path = item.path().lexically_relative(source).generic_u8string();
        const auto target = destination / relativePath(path);
        if (item.is_directory()) {
            fs::create_directories(target);
            continue;
        }
        if (!item.is_regular_file()) throw std::runtime_error("release contains a non-regular file");
        fs::create_directories(target.parent_path());
        std::ifstream input(item.path(), std::ios::binary);
        std::ofstream output(target, std::ios::binary);
        if (!input || !output) throw std::runtime_error("open release payload");
        FileEntry file{path, 0, {}};
        // 每次最多读取一块，把相同的字节写入副本并计算 MD5。尾块使用实际读取长度。
        while (input.read(bytes.data(), bytes.size()) || input.gcount()) {
            const auto count = input.gcount();
            output.write(bytes.data(), count);
            file.size += count;
            file.hashes.push_back(md5(bytes.data(), static_cast<size_t>(count)));
        }
        // 确认源文件读到了末尾，且副本写入成功，再把该文件登记到清单中。
        output.close();
        if (!input.eof() || !output) throw std::runtime_error("copy release payload");
        files.push_back(std::move(file));
    }
    return files;
}

void publish(const fs::path& root, const fs::path& library, const std::string& app, const std::string& version,
             fs::path source) {
    // 第一步：检查软件 ID、版本号和解压后的输入目录。
    validateId(app);
    validateId(version);
    source = fs::absolute(source).lexically_normal();
    checkPath(source);
    if (!fs::is_directory(source)) throw std::runtime_error("source must be an extracted software directory");
    const auto appDir = library / relativePath(app);
    checkPath(library);
    fs::create_directories(library);
    // 防止源目录包含发布库，递归复制时把发布库再次复制进去。
    for (auto parent = library; !parent.empty();) {
        if (fs::equivalent(source, parent)) throw std::runtime_error("source contains the publication library");
        const auto next = parent.parent_path();
        if (next == parent) break;
        parent = next;
    }
    // 发布库由中心维护，源目录也不能位于发布库内。
    for (auto parent = source; !parent.empty();) {
        if (fs::equivalent(library, parent)) throw std::runtime_error("use an input directory outside published");
        const auto next = parent.parent_path();
        if (next == parent) break;
        parent = next;
    }
    const auto lockPath = library / L".publish.lock";
    checkPath(lockPath);
    Handle lock{CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (lock.value == INVALID_HANDLE_VALUE) throwLastWin32Error("lock application publication");
    const auto latest = appDir / L"latest.json";
    checkPath(latest);
    fs::path directory;
    // 第二步：确定游戏盘目标目录。首次用源目录名，后续沿用已有映射。
    if (fs::exists(latest)) {
        directory = readTargetDirectory(readText(latest));
    } else {
        if (!fs::is_directory(root) || !fs::equivalent(root, source.parent_path()))
            throw std::runtime_error("first publication must come from a direct child of the source root");
        directory = relativePath(source.filename().u8string());
        // Windows 目录名按不区分大小写比较，防止两个软件映射到同一个游戏盘目录。
        for (const auto& other : fs::directory_iterator(library)) {
            const auto record = other.path() / L"latest.json";
            if (!other.is_directory() || !fs::exists(record)) continue;
            checkPath(record);
            const auto used = readTargetDirectory(readText(record));
            if (CompareStringOrdinal(directory.c_str(), -1, used.c_str(), -1, TRUE) == CSTR_EQUAL)
                throw std::runtime_error("game directory already assigned to another software ID");
        }
    }
    // 第三步：准备指定版本的文件和清单，或接续未完成的发布。
    fs::create_directories(appDir);
    const auto release = appDir / relativePath(version);
    const auto manifestPath = release / L"manifest.json";
    const auto pending = appDir / (L".publishing-" + release.filename().wstring() + L".json");
    checkPath(manifestPath);
    checkPath(pending);
    const auto record = releaseRecord(version, directory);
    if (fs::exists(manifestPath)) {
        // 清单已写好且记录仍显示发布未完成时，可以跳过文件复制，继续切换最新版本。
        if (!fs::exists(pending) || readText(pending) != record ||
            (fs::exists(latest) && readVersion(readText(latest)) == version))
            throw std::runtime_error("version already exists");
        parse(readText(manifestPath));
    } else {
        // 先登记待发布版本。若目录已经存在，只有对应的未完成任务可以重试。
        if (fs::exists(release) && (!fs::exists(pending) || readText(pending) != record))
            throw std::runtime_error("version directory already exists");
        replaceText(pending, record);
        fs::create_directories(release / L"files");
        const auto manifest = serialize(inventory(source, release / L"files"));
        parse(manifest);
        // 清单就绪前，中心无法按版本提供该目录中的文件。
        replaceText(manifestPath, manifest);
    }
    // 第四步：切换最新版本。之后的版本查询会返回本次发布结果。
    replaceText(latest, record);
    std::error_code ignored;
    fs::remove(pending, ignored);
    std::cout << "published " << app << ' ' << version << '\n';
}

size_t readBlockNumber(const Socket& socket) {
    const auto text = receiveFrame(socket, 24);
    size_t value{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error("invalid block number");
    return value;
}

void serveConnection(const Socket& socket, const fs::path& root) {
    configureStream(socket);
    setTimeout(socket);
    // 同一连接连续取同一版本的数据块时，复用已经解析的文件清单。
    std::string cachedRelease;
    std::vector<FileEntry> files;
    for (;;) {
        const auto op = receiveFrame(socket, 16);
        if (op == "ping") {
            // 探测请求只返回服务标识，响应后结束这条连接。
            sendFrame(socket, "ok");
            sendFrame(socket, "SharedDiskTest.Center");
            return;
        }
        try {
            const auto app = receiveFrame(socket, 64);
            validateId(app);
            const auto folder = root / relativePath(app);
            std::string reply;
            if (op == "latest") {
                // 每次从磁盘读取最新版本记录，让手动发布立即对后续查询生效。
                reply = readText(folder / L"latest.json");
            } else if (op == "manifest" || op == "block" || op == "blocks") {
                const auto version = receiveFrame(socket, 64);
                validateId(version);
                const auto release = folder / relativePath(version);
                const auto key = app + "/" + version;
                // 取清单需要返回原始 JSON，取块只在切换版本时重新加载清单。
                if (op == "manifest" || cachedRelease != key) {
                    reply = readText(release / L"manifest.json");
                    files = parse(reply);
                    cachedRelease = key;
                }
                if (op != "manifest") {
                    // 单块和批量读取共用范围检查，尾块按实际长度读取。
                    const auto path = receiveFrame(socket, 4096);
                    const auto first = readBlockNumber(socket);
                    const auto count = op == "blocks" ? readBlockNumber(socket) : size_t{1};
                    const auto file = std::find_if(files.begin(), files.end(), [&](const FileEntry& entry) {
                        return entry.path == path;
                    });
                    if (file == files.end()) throw std::runtime_error("unknown file");
                    reply.resize(blockRangeSize(*file, first, count));
                    const uint64_t offset = static_cast<uint64_t>(first) * blockSize;
                    std::ifstream input(release / L"files" / relativePath(path), std::ios::binary);
                    if (!input.seekg(offset) ||
                        !input.read(reply.data(), static_cast<std::streamsize>(reply.size())))
                        throw std::runtime_error("read published block");
                }
            } else {
                throw std::runtime_error("unsupported release request");
            }
            // 成功时先回状态再回数据。处理失败时回错误原因并结束连接。
            sendFrame(socket, "ok");
            sendFrame(socket, reply);
        } catch (const std::exception& error) {
            sendFrame(socket, "error");
            sendFrame(socket, error.what());
            return;
        }
    }
}

std::wstring stopEventName(const sockaddr_in& address) {
    // 把地址和端口转成文本，使 serve 和 stop 可以独立算出同一个事件名。
    wchar_t ip[INET_ADDRSTRLEN]{};
    if (!InetNtopW(AF_INET, &address.sin_addr, ip, INET_ADDRSTRLEN))
        throw std::runtime_error("format center address");
    return std::wstring(L"Local\\SharedDiskTest.Center.Stop.") + ip + L"." + std::to_wstring(ntohs(address.sin_port));
}

void stopCenter(const char* ip, const char* port) {
    Winsock winsock;
    const auto name = stopEventName(endpoint(ip, port));
    // 打开常驻进程创建的事件，将它设为有信号状态，供监听循环检查。
    Handle signal{OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str())};
    if (!signal.value && GetLastError() == ERROR_FILE_NOT_FOUND)
        throw std::runtime_error("center stop event not found");
    if (!signal.value || !SetEvent(signal.value)) throwLastWin32Error("stop center");
}

void serve(const fs::path& root, const char* ip, const char* port) {
    // 绑定监听地址，创建用于接收 stop 命令的命名事件。
    Winsock winsock;
    Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    const auto address = endpoint(ip, port);
    if (bind(listener.fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ||
        listen(listener.fd, SOMAXCONN)) throw std::runtime_error("listen for release requests");
    const auto name = stopEventName(address);
    Handle stop{CreateEventW(nullptr, TRUE, FALSE, name.c_str())};
    if (!stop.value) throwLastWin32Error("create center stop event");
    if (GetLastError() == ERROR_ALREADY_EXISTS) throw std::runtime_error("center stop event already exists");
    const auto connections = std::make_shared<std::atomic<unsigned>>(0);
    std::cout << "center ready on " << ip << ':' << port << std::endl;
    while (WaitForSingleObject(stop.value, 0) == WAIT_TIMEOUT) {
        // 最多等待新连接 200 毫秒，超时后重新检查停止事件。
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener.fd, &readable);
        timeval timeout{0, 200000};
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) throw std::runtime_error("wait for center connections");
        if (ready == 0 || WaitForSingleObject(stop.value, 0) == WAIT_OBJECT_0) continue;
        Socket client(accept(listener.fd, nullptr, nullptr));
        // 没有空闲名额时关闭新接入的连接，其余连接交给各自的工作线程。
        if (connections->load() >= 16) continue;
        ++*connections;
        try {
            std::thread([root, connections, client = std::move(client)] {
                // 线程初始化自己的 WinRT 环境，退出时归还连接名额。
                try {
                    winrt::init_apartment();
                    try { serveConnection(client, root); } catch (...) {}
                    winrt::uninit_apartment();
                } catch (...) {}
                --*connections;
            }).detach();
        } catch (...) {
            --*connections;
            throw;
        }
    }
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        // 初始化 JSON 所需的 WinRT 环境，设置软件源目录和独立的发布库路径。
        winrt::init_apartment();
        const game::fs::path root = LR"(D:\ksource_test)";
        const game::fs::path library = LR"(D:\ksource_test_published)";
        // 根据子命令和参数个数分派到监听、停止或手动发布。
        const std::wstring_view operation = argc > 1 ? argv[1] : L"";
        if (argc == 4 && operation == L"serve")
            serve(library, logging::utf8(argv[2]).c_str(), logging::utf8(argv[3]).c_str());
        else if (argc == 4 && operation == L"stop")
            stopCenter(logging::utf8(argv[2]).c_str(), logging::utf8(argv[3]).c_str());
        else if (argc == 6 && operation == L"publish" && std::wstring_view(argv[4]) == L"--from")
            publish(root, library, logging::utf8(argv[2]), logging::utf8(argv[3]), argv[5]);
        else
            throw std::runtime_error("usage: mini-center serve|stop <ipv4> <port> | publish <id> <version> --from <directory>");
        return 0;
    } catch (const winrt::hresult_error& error) {
        std::cerr << winrt::to_string(error.message()) << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1; // 出错时返回非零退出码。
}
