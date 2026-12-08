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
        while (input.read(bytes.data(), bytes.size()) || input.gcount()) {
            const auto count = input.gcount();
            output.write(bytes.data(), count);
            file.size += count;
            file.hashes.push_back(md5(bytes.data(), static_cast<size_t>(count)));
        }
        output.close();
        if (!input.eof() || !output) throw std::runtime_error("copy release payload");
        files.push_back(std::move(file));
    }
    return files;
}

void publish(const fs::path& root, const fs::path& library, const std::string& app, const std::string& version,
             fs::path source) {
    validateId(app);
    validateId(version);
    source = fs::absolute(source).lexically_normal();
    checkPath(source);
    if (!fs::is_directory(source)) throw std::runtime_error("source must be an extracted software directory");
    const auto appDir = library / relativePath(app);
    checkPath(library);
    fs::create_directories(library);
    for (auto parent = library; !parent.empty();) {
        if (fs::equivalent(source, parent)) throw std::runtime_error("source contains the publication library");
        const auto next = parent.parent_path();
        if (next == parent) break;
        parent = next;
    }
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
    if (fs::exists(latest)) {
        directory = readTargetDirectory(readText(latest));
    } else {
        if (!fs::is_directory(root) || !fs::equivalent(root, source.parent_path()))
            throw std::runtime_error("first publication must come from a direct child of the source root");
        directory = relativePath(source.filename().u8string());
        for (const auto& other : fs::directory_iterator(library)) {
            const auto record = other.path() / L"latest.json";
            if (!other.is_directory() || !fs::exists(record)) continue;
            checkPath(record);
            const auto used = readTargetDirectory(readText(record));
            if (CompareStringOrdinal(directory.c_str(), -1, used.c_str(), -1, TRUE) == CSTR_EQUAL)
                throw std::runtime_error("game directory already assigned to another software ID");
        }
    }
    fs::create_directories(appDir);
    const auto release = appDir / relativePath(version);
    const auto manifestPath = release / L"manifest.json";
    const auto pending = appDir / (L".publishing-" + release.filename().wstring() + L".json");
    checkPath(manifestPath);
    checkPath(pending);
    const auto record = releaseRecord(version, directory);
    if (fs::exists(manifestPath)) {
        if (!fs::exists(pending) || readText(pending) != record ||
            (fs::exists(latest) && readVersion(readText(latest)) == version))
            throw std::runtime_error("version already exists");
        parse(readText(manifestPath));
    } else {
        if (fs::exists(release) && (!fs::exists(pending) || readText(pending) != record))
            throw std::runtime_error("version directory already exists");
        replaceText(pending, record);
        fs::create_directories(release / L"files");
        const auto manifest = serialize(inventory(source, release / L"files"));
        parse(manifest);
        // 清单就绪前，中心无法按版本提供该目录中的文件。
        replaceText(manifestPath, manifest);
    }
    replaceText(latest, record);
    std::error_code ignored;
    fs::remove(pending, ignored);
    std::cout << "published " << app << ' ' << version << '\n';
}

void serveConnection(const Socket& socket, const fs::path& root) {
    configureStream(socket);
    setTimeout(socket);
    std::string cachedRelease;
    std::vector<FileEntry> files;
    for (;;) {
        const auto op = receiveFrame(socket, 16);
        if (op == "ping") {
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
                reply = readText(folder / L"latest.json");
            } else if (op == "manifest" || op == "block") {
                const auto version = receiveFrame(socket, 64);
                validateId(version);
                const auto release = folder / relativePath(version);
                const auto key = app + "/" + version;
                if (op == "manifest" || cachedRelease != key) {
                    reply = readText(release / L"manifest.json");
                    files = parse(reply);
                    cachedRelease = key;
                }
                if (op == "block") {
                    const auto path = receiveFrame(socket, 4096);
                    const auto index = receiveFrame(socket, 24);
                    size_t block{};
                    const auto end = index.data() + index.size();
                    const auto decoded = std::from_chars(index.data(), end, block);
                    const auto file = std::find_if(files.begin(), files.end(), [&](const FileEntry& entry) {
                        return entry.path == path;
                    });
                    if (decoded.ec != std::errc{} || decoded.ptr != end ||
                        file == files.end() || block >= file->hashes.size())
                        throw std::runtime_error("unknown file or block");
                    const uint64_t offset = static_cast<uint64_t>(block) * blockSize;
                    reply.resize(static_cast<size_t>(std::min<uint64_t>(blockSize, file->size - offset)));
                    std::ifstream input(release / L"files" / relativePath(path), std::ios::binary);
                    if (!input.seekg(offset) ||
                        !input.read(reply.data(), static_cast<std::streamsize>(reply.size())))
                        throw std::runtime_error("read published block");
                }
            } else {
                throw std::runtime_error("unsupported release request");
            }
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
    wchar_t ip[INET_ADDRSTRLEN]{};
    if (!InetNtopW(AF_INET, &address.sin_addr, ip, INET_ADDRSTRLEN))
        throw std::runtime_error("format center address");
    return std::wstring(L"Local\\SharedDiskTest.Center.Stop.") + ip + L"." + std::to_wstring(ntohs(address.sin_port));
}

void stopCenter(const char* ip, const char* port) {
    Winsock winsock;
    const auto name = stopEventName(endpoint(ip, port));
    Handle signal{OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str())};
    if (!signal.value && GetLastError() == ERROR_FILE_NOT_FOUND)
        throw std::runtime_error("center stop event not found");
    if (!signal.value || !SetEvent(signal.value)) throwLastWin32Error("stop center");
}

void serve(const fs::path& root, const char* ip, const char* port) {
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
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(listener.fd, &readable);
        timeval timeout{0, 200000};
        const int ready = select(0, &readable, nullptr, nullptr, &timeout);
        if (ready == SOCKET_ERROR) throw std::runtime_error("wait for center connections");
        if (ready == 0 || WaitForSingleObject(stop.value, 0) == WAIT_OBJECT_0) continue;
        Socket client(accept(listener.fd, nullptr, nullptr));
        if (connections->load() >= 16) continue;
        ++*connections;
        try {
            std::thread([root, connections, client = std::move(client)] {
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
        winrt::init_apartment();
        const game::fs::path root = LR"(D:\ksource_test)";
        const game::fs::path library = LR"(D:\ksource_test_published)";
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
    return 1;
}
