static bool matches_image(const std::string& path, const unsigned char* expected) {
    Socket binary;
    binary.fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st{};
    if (binary.fd < 0 || fstat(binary.fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) return false;
    auto* bytes = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, binary.fd, 0);
    if (bytes == MAP_FAILED) return false;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, static_cast<CC_LONG>(st.st_size), digest);
    munmap(bytes, st.st_size);
    return !std::memcmp(digest, expected, sizeof digest);
}

static std::string pair_root() {
    const char* path = std::getenv("PAL_SHELL_BASH_ROOT");
    return path && *path == '/' ? path : "";
}

bool BashPool::compatible() {
    auto root = pair_root();
    return !root.empty() && matches_image(root + "/bash", shell_digest) &&
           matches_image(root + "/slot.bundle", bundle_digest);
}

static int make_pair(int* pair, bool pipe_mode = false) {
    if (pipe_mode ? pipe(pair) : socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
    if (fcntl(pair[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(pair[1], F_SETFD, FD_CLOEXEC) == 0)
        return 0;
    int error = errno;
    close(pair[0]);
    close(pair[1]);
    errno = error;
    return -1;
}
