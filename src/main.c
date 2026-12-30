#define _GNU_SOURCE
#include <omp.h>
#include <stdatomic.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <pwd.h>
#include <grp.h>
#include <time.h>

static int show_all = 0;
static int live = 0;
static int colors, icons, raw_bytes;

struct row {
    char perms[12];
    char links[32];
    const char *user;
    const char *group;
    char size[32];
    char modified[32];
    char *name;
    char *target;
    struct folder *folder;
    mode_t target_mode;
    unsigned unit;
};

static const struct row header = {
    .perms = "Permissions", .links = "Link", .user = "User", .group = "Group",
    .size = "Size", .modified = "Date Modified", .name = "Name"
};

struct widths {
    int perms, links, user, group, size, modified;
};

int listdir(const char *path);
void permission_string(mode_t mode, char *str);

static int wider(int width, const char *value) {
    int len = (int)strlen(value);
    return len > width ? len : width;
}

static void measure_row(struct widths *w, const struct row *row) {
    w->perms = wider(w->perms, row->perms);
    w->links = wider(w->links, row->links);
    w->user = wider(w->user, row->user);
    w->group = wider(w->group, row->group);
    w->size = wider(w->size, row->size);
    w->modified = wider(w->modified, row->modified);
}

// Keep the size text free of escape sequences so widths reflect what is visible.
static void format_size(struct row *row, uintmax_t bytes) {
    static const char *const units[] = {"B", "KB", "MB", "GB", "TB", "PB", "EB"};
    unsigned unit = 0;
    double value = (double)bytes;
    while (value >= 1024.0 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024.0;
        unit++;
    }
    // Round directly to whole units from 10 up to avoid double rounding.
    unsigned tenths = value < 10.0 ? (unsigned)(value * 10.0 + 0.5)
                                   : (unsigned)(value + 0.5) * 10;
    if (!raw_bytes && tenths == 10240 && unit + 1 < sizeof(units) / sizeof(units[0])) {
        tenths = 10;
        unit++;
    }
    row->unit = unit;
    if (raw_bytes)
        snprintf(row->size, sizeof(row->size), "%ju", bytes);
    else if (tenths % 10)
        snprintf(row->size, sizeof(row->size), "%u.%u%s", tenths / 10, tenths % 10, units[unit]);
    else
        snprintf(row->size, sizeof(row->size), "%u%s", tenths / 10, units[unit]);
}

#define RESET       "\033[0m"
#define UNDERLINE   "\033[4m"
#define GRAY        "\033[1;90m"
#define RED         "\033[31m"
#define GREEN       "\033[32m"
#define YELLOW      "\033[33m"
#define BLUE        "\033[34m"
#define MAGENTA     "\033[35m"
#define CYAN        "\033[36m"
#define BOLD_RED    "\033[1;31m"
#define BOLD_GREEN  "\033[1;32m"
#define BOLD_YELLOW "\033[1;33m"
#define BOLD_BLUE   "\033[1;34m"

// Nerd Font glyphs. Specific names take precedence over file extensions.
struct style {
    const char *key, *icon, *color;
};

static const struct style directories[] = {
    {"Desktop", "", BLUE}, {"Documents", "󰲂", BLUE}, {"Downloads", "󰉍", BLUE},
    {"Music", "󱍙", BLUE}, {"Pictures", "󰉏", BLUE}, {"Videos", "", BLUE},
    {".config", "", BLUE}, {".git", "", BLUE}, {".github", "", BLUE},
    {".ssh", "󰢬", BLUE}, {"src", "󰣞", BLUE}, {"build", "󱧼", BLUE},
    {"include", "", BLUE}, {"node_modules", "", BLUE},
    {NULL, "", BLUE}
};

static const struct style filenames[] = {
    {"README", "󰂺", "\033[1;4;33m"}, {"README.md", "󰂺", "\033[1;4;33m"},
    {"Makefile", "", "\033[1;4;33m"}, {"CMakeLists.txt", "", "\033[1;4;33m"},
    {"Dockerfile", "", "\033[1;4;33m"}, {"Cargo.toml", "", "\033[1;4;33m"},
    {"package.json", "", "\033[1;4;33m"}, {"LICENSE", "", ""}, {"go.mod", "", ""},
    {".gitignore", "󰊢", ""}, {".env", "", ""}, {".bashrc", "󱆃", ""},
    {".bash_history", "󱆃", ""}, {".bash_profile", "󱆃", ""}, {".bash_logout", "󱆃", ""},
    {".profile", "󱆃", ""}, {".zshrc", "󱆃", ""},
    {NULL, "󰡯", ""}
};

static const struct style extensions[] = {
    {"c", "", BOLD_YELLOW}, {"h", "", BOLD_YELLOW}, {"cpp", "", BOLD_YELLOW},
    {"cc", "", BOLD_YELLOW}, {"cxx", "", BOLD_YELLOW}, {"hpp", "", BOLD_YELLOW},
    {"o", "", YELLOW}, {"a", "", YELLOW}, {"so", "", YELLOW},
    {"bin", "", ""}, {"exe", "", ""}, {"vim", "", ""},
    {"rs", "", BOLD_YELLOW}, {"go", "", BOLD_YELLOW}, {"py", "", BOLD_YELLOW},
    {"pyc", "", YELLOW}, {"java", "", BOLD_YELLOW}, {"class", "", YELLOW},
    {"kt", "", BOLD_YELLOW}, {"lua", "", BOLD_YELLOW}, {"rb", "", BOLD_YELLOW},
    {"php", "", BOLD_YELLOW}, {"pl", "", BOLD_YELLOW}, {"tex", "", BOLD_YELLOW},
    {"js", "", BOLD_YELLOW}, {"ts", "", BOLD_YELLOW}, {"jsx", "", BOLD_YELLOW},
    {"tsx", "", BOLD_YELLOW}, {"html", "", ""}, {"css", "", BOLD_YELLOW},
    {"sh", "", ""}, {"bash", "", ""}, {"zsh", "", ""}, {"fish", "", ""},
    {"json", "", ""}, {"toml", "", ""}, {"yaml", "", ""}, {"yml", "", ""},
    {"ini", "󱁻", ""}, {"conf", "󱁻", ""}, {"xml", "󰗀", ""}, {"lock", "", ""},
    {"db", "", ""}, {"sqlite", "", ""}, {"sql", "", BOLD_YELLOW},
    {"txt", "", ""}, {"md", "", ""}, {"log", "", YELLOW}, {"pdf", "", GREEN},
    {"docx", "", GREEN}, {"xlsx", "", GREEN}, {"pptx", "", GREEN},
    {"jpg", "", MAGENTA}, {"jpeg", "", MAGENTA}, {"png", "", MAGENTA},
    {"webp", "", MAGENTA}, {"gif", "", MAGENTA}, {"svg", "󰕙", MAGENTA},
    {"ico", "", MAGENTA}, {"ttf", "", ""},
    {"mp4", "", "\033[1;35m"}, {"mkv", "", "\033[1;35m"}, {"webm", "", "\033[1;35m"},
    {"mp3", "", CYAN}, {"wav", "", CYAN}, {"flac", "", CYAN},
    {"zip", "", RED}, {"gz", "", RED}, {"tgz", "", RED}, {"tar", "", RED},
    {"xz", "", RED}, {"zst", "", RED}, {"7z", "", RED}, {"rar", "", RED},
    {"deb", "", RED}, {"rpm", "", RED}, {"iso", "", RED},
    {NULL, "", ""}
};

static const struct style *lookup_style(const struct style *table, const char *name,
                                        int (*compare)(const char *, const char *)) {
    while (table->key && compare(table->key, name)) table++;
    return table;
}

static struct style name_style(const struct row *row) {
    const char *name = row->name;
    if (row->perms[0] == 'd') {
        struct style dir = *lookup_style(directories, name, strcmp);
        if (!dir.key && !strcmp(row->size, raw_bytes ? "0" : "0B")) dir.icon = "";
        dir.color = BOLD_BLUE;
        return dir;
    }
    if (row->perms[0] == 'l')
        return (struct style){NULL, S_ISDIR(row->target_mode) ? "" : "", CYAN};
    if (row->perms[0] == 'p') return (struct style){NULL, "󰟥", YELLOW};
    if (row->perms[0] == 's') return (struct style){NULL, "", MAGENTA};

    const struct style *style = lookup_style(filenames, name, strcmp);
    const char *ext = strrchr(name, '.');
    if (!style->key && ext) style = lookup_style(extensions, ext + 1, strcasecmp);
    struct style result = *style;
    if (strchr(row->perms, 'x')) result.color = BOLD_GREEN;
    return result;
}

static void field(const char *text, int width, const char *color) {
    if (!colors || !*color) {
        printf("%*s", width, text);
        return;
    }
    // Pad outside the styled span, especially for underlined headers.
    int padding = width ? abs(width) - (int)strlen(text) : 0;
    if (width > 0 && padding > 0) printf("%*s", padding, "");
    printf("%s%s" RESET, color, text);
    if (width < 0 && padding > 0) printf("%*s", padding, "");
}

static void print_permissions(const char *perms, int width) {
    if (!colors) {
        printf("%-*s", width, perms);
        return;
    }
    const char *last = "";
    for (int i = 0; i < 10; i++) {
        const char *color;
        switch (perms[i]) {
            case 'd': color = BOLD_BLUE; break;
            case 'l': color = CYAN; break;
            case 'r': color = i == 1 ? BOLD_YELLOW : YELLOW; break;
            case 'w': color = RED; break;
            case 'x': color = i == 3 && perms[0] == '.' ? "\033[4;32m" : GREEN; break;
            case '-': color = GRAY; break;
            default:  color = ""; break;
        }
        if (strcmp(color, last)) {
            if (*last) fputs(RESET, stdout);
            fputs(color, stdout);
            last = color;
        }
        putchar(perms[i]);
    }
    if (*last) fputs(RESET, stdout);
    printf("%*s", width - 10, "");
}

static void print_name(const struct row *row) {
    if (!colors && !icons) {
        fputs(row->name, stdout);
    } else {
        struct style style = name_style(row);
        if (icons) {
            field(style.icon, 0, row->perms[0] == 'd' ? BLUE : style.color);
            putchar(' ');
        }
        field(row->name, 0, style.color);
    }
    if (row->target) {
        field(" -> ", 0, row->target_mode ? GRAY : RED);
        const char *color = !row->target_mode ? "\033[4;31m" :
                            S_ISDIR(row->target_mode) ? BOLD_BLUE : "";
        field(row->target, 0, color);
    }
}

static void print_output(const struct widths *w, const struct row *row) {
    int heading = row == &header;
    const char *size_color = row->unit >= 3 ? BOLD_RED : row->unit == 2 ? BOLD_YELLOW :
                             row->unit == 1 ? BOLD_GREEN : GREEN;
    if (row->size[0] == '?' || row->size[0] == '-') size_color = GRAY;
    if (heading) field(row->perms, -w->perms, UNDERLINE);
    else print_permissions(row->perms, w->perms);
    putchar(' ');
    field(row->links, w->links, heading ? UNDERLINE : BOLD_RED);
    putchar(' ');
    field(row->user, -w->user, heading ? UNDERLINE : BOLD_YELLOW);
    putchar(' ');
    field(row->group, -w->group, heading ? UNDERLINE : BOLD_YELLOW);
    putchar(' ');
    field(row->size, w->size, heading ? UNDERLINE : size_color);
    putchar(' ');
    field(row->modified, -w->modified, heading ? UNDERLINE : BLUE);
    putchar(' ');
    if (heading) field(row->name, 0, UNDERLINE);
    else print_name(row);
    putchar('\n');
}

static char *read_link_target(int fd, const char *name, off_t size) {
    // Some links report a size of zero or change between fstatat and readlinkat.
    size_t capacity = size > 0 ? (size_t)size + 1 : 256;
    for (;;) {
        char *target = malloc(capacity);
        if (!target) return NULL;

        ssize_t len = readlinkat(fd, name, target, capacity);
        if (len < 0) {
            free(target);
            return NULL;
        }
        if ((size_t)len < capacity) {
            target[len] = '\0';
            return target;
        }
        free(target);
        capacity *= 2;
    }
}

static int compare_names(const char *a, const char *b) {
    int a_hidden = a[0] == '.';
    int b_hidden = b[0] == '.';
    if (a_hidden != b_hidden) return a_hidden ? -1 : 1;

    int order = strcasecmp(a, b);
    return order != 0 ? order : strcmp(a, b);
}

static void merge_sort(struct row *rows, size_t count, struct row *buffer) {
    if (count < 2) return;

    size_t mid = count / 2;
    merge_sort(rows, mid, buffer);
    merge_sort(rows + mid, count - mid, buffer);

    // Copy the left half. Any remaining rows on the right are already in place.
    memcpy(buffer, rows, mid * sizeof(*buffer));
    size_t left = 0, right = mid, out = 0;
    while (left < mid) {
        if (right < count && compare_names(rows[right].name, buffer[left].name) < 0)
            rows[out++] = rows[right++];
        else
            rows[out++] = buffer[left++];
    }
}

enum account_type { USER, GROUP };
struct account {
    struct account *next;
    id_t id;
    enum account_type type;
    char name[];
};

enum { CACHE_BUCKETS = 64 };
struct name_cache {
    struct account *buckets[CACHE_BUCKETS];
};

static const char *cached_name(struct name_cache *cache, enum account_type type, id_t id) {
    struct account **bucket = &cache->buckets[id % CACHE_BUCKETS];
    for (struct account *a = *bucket; a; a = a->next) {
        if (a->id == id && a->type == type) return a->name;
    }

    const char *name = "?";
    if (type == USER) {
        struct passwd *pw = getpwuid(id);
        if (pw) name = pw->pw_name;
    } else {
        struct group *gr = getgrgid(id);
        if (gr) name = gr->gr_name;
    }

    size_t len = strlen(name) + 1;
    struct account *a = malloc(sizeof(*a) + len);
    if (!a) return NULL;
    a->id = id;
    a->type = type;
    memcpy(a->name, name, len);
    a->next = *bucket;
    *bucket = a;
    return a->name;
}

static void free_names(struct name_cache *cache) {
    for (size_t i = 0; i < CACHE_BUCKETS; i++) {
        struct account *a = cache->buckets[i];
        while (a) {
            struct account *next = a->next;
            free(a);
            a = next;
        }
    }
}

// Totals for a directory in the listing. Each task accumulates its own part
// of the tree before merging it into the directory and ".".
struct folder {
    dev_t device;
    ino_t inode;
    uintmax_t bytes;
    int error;
};

struct partial {
    struct folder *folder;
    uintmax_t bytes, total;
};

// Track each multiply linked inode once per folder and once overall.
struct hard_link {
    dev_t device;
    ino_t inode;
    struct folder *folder;
};

enum { SHARD_BITS = 6, SHARDS = 1 << SHARD_BITS, MAX_WORKERS = 16 };
struct link_table {
    _Alignas(64) omp_lock_t lock;
    struct hard_link *slots;
    size_t capacity, used;
};

struct sizes {
    struct link_table links[SHARDS];
    struct folder root;
    size_t dot_row;
    size_t folders;
    int task_limit;
    atomic_int pending;
};

// Use the high bits to choose an independently locked table, and the low
// bits to choose a slot within it.
static uint64_t link_hash(ino_t inode) {
    return (uint64_t)inode * 11400714819323198485ULL;
}

static struct hard_link *find_link(struct link_table *table, struct hard_link key, int *first) {
    size_t index = link_hash(key.inode) & (table->capacity - 1);
    while (table->slots[index].folder) {
        struct hard_link *slot = &table->slots[index];
        if (slot->inode == key.inode && slot->device == key.device) {
            if (first) *first = 0;
            if (slot->folder == key.folder) return slot;
        }
        index = (index + 1) & (table->capacity - 1);
    }
    return &table->slots[index];
}

static int grow_table(struct link_table *table) {
    size_t capacity = table->capacity ? table->capacity * 2 : 64;
    struct hard_link *entries = calloc(capacity, sizeof(*entries));
    if (!entries) return -1;
    size_t old_capacity = table->capacity;
    struct hard_link *old = table->slots;
    table->capacity = capacity;
    table->slots = entries;
    for (size_t i = 0; i < old_capacity; ++i) {
        struct hard_link *link = &old[i];
        if (link->folder) *find_link(table, *link, NULL) = *link;
    }
    free(old);
    return 0;
}

static int add_file_size(struct sizes *sizes, struct partial *sum, const struct stat *st) {
    if (!S_ISREG(st->st_mode) && !S_ISLNK(st->st_mode)) return 0;
    int first = 1;
    if (st->st_nlink > 1) {
        size_t shard = link_hash(st->st_ino) >> (64 - SHARD_BITS);
        struct link_table *table = &sizes->links[shard];
        omp_set_lock(&table->lock);
        if (table->used * 3 >= table->capacity * 2 && grow_table(table) < 0) {
            omp_unset_lock(&table->lock);
            return ENOMEM;
        }
        struct hard_link key = {st->st_dev, st->st_ino, sum->folder};
        struct hard_link *link = find_link(table, key, &first);
        int duplicate = link->folder != NULL;
        if (!duplicate) {
            *link = key;
            table->used++;
        }
        omp_unset_lock(&table->lock);
        if (duplicate) return 0;
    }
    uintmax_t bytes = (uintmax_t)st->st_size;
    if (st->st_size < 0 || UINTMAX_MAX - sum->bytes < bytes ||
        (first && UINTMAX_MAX - sum->total < bytes)) return EOVERFLOW;
    sum->bytes += bytes;
    if (first) sum->total += bytes;
    return 0;
}

struct ancestor {
    dev_t device;
    ino_t inode;
    const struct ancestor *parent;
};

static int scan_dir(int fd, const struct ancestor *ancestors, struct sizes *sizes,
                    struct partial *sum);

static void scan_task(int fd, const struct ancestor *path, struct sizes *sizes,
                      struct folder *folder) {
    struct partial sum = {.folder = folder};
    int err = scan_dir(fd, path, sizes, &sum);
    #pragma omp critical(merge_sizes)
    {
        if (UINTMAX_MAX - folder->bytes < sum.bytes ||
            UINTMAX_MAX - sizes->root.bytes < sum.total) err = EOVERFLOW;
        if (err) {
            folder->error = err;
        } else {
            folder->bytes += sum.bytes;
            sizes->root.bytes += sum.total;
        }
    }
}

// Only queue a few open directories per worker. A queued task can outlive
// its parent, so it needs a private copy of the cycle detection chain.
static int queue_subtree(int fd, const struct ancestor *node, struct sizes *sizes,
                         struct folder *folder) {
    if (atomic_load_explicit(&sizes->pending, memory_order_relaxed) >= sizes->task_limit)
        return 0;

    enum { MAX_QUEUED_DEPTH = 32 };
    struct ancestor path[MAX_QUEUED_DEPTH];
    int depth = 0;
    for (; node; node = node->parent) {
        if (depth == MAX_QUEUED_DEPTH) return 0;
        path[depth++] = *node;
    }

    atomic_fetch_add(&sizes->pending, 1);
    #pragma omp task firstprivate(fd, path, depth, sizes, folder)
    {
        for (int i = 0; i < depth - 1; i++) path[i].parent = &path[i + 1];
        scan_task(fd, path, sizes, folder);
        atomic_fetch_sub(&sizes->pending, 1);
    }
    return 1;
}

// This call owns fd. Read entries in batches without allocating a DIR
// stream and querying the descriptor flags for every subdirectory.
static int scan_dir(int fd, const struct ancestor *ancestors, struct sizes *sizes,
                    struct partial *sum) {
    int error = 0;
    enum { READ_SIZE = 16384 };
    char *buf = malloc(READ_SIZE);
    if (!buf) {
        close(fd);
        return ENOMEM;
    }
    ssize_t length = 0, offset = 0;
    for (;;) {
        if (offset == length) {
            length = getdents64(fd, buf, READ_SIZE);
            if (length <= 0) {
                if (length < 0) error = errno;
                break;
            }
            offset = 0;
        }
        struct dirent64 *entry = (struct dirent64 *)(buf + offset);
        offset += entry->d_reclen;
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        struct stat info;
        if (entry->d_type != DT_DIR) {
            if (fstatat(fd, name, &info, AT_SYMLINK_NOFOLLOW) < 0) {
                error = errno;
                break;
            }
            if (!S_ISDIR(info.st_mode)) {
                error = add_file_size(sizes, sum, &info);
                if (error) break;
                continue;
            }
        }

        int child = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0) {
            error = errno;
            break;
        }
        if (fstat(child, &info) < 0) {
            error = errno;
            close(child);
            break;
        }
        for (const struct ancestor *a = ancestors; a; a = a->parent) {
            if (a->device == info.st_dev && a->inode == info.st_ino) {
                error = ELOOP;
                break;
            }
        }
        if (error) {
            close(child);
            break;
        }
        struct ancestor next = {info.st_dev, info.st_ino, ancestors};
        if (queue_subtree(child, &next, sizes, sum->folder)) continue;
        error = scan_dir(child, &next, sizes, sum);
        if (error) break;
    }
    free(buf);
    close(fd);
    return error;
}

static int prepare_size(struct row *row, const struct stat *st, struct sizes *sizes, size_t index) {
    row->folder = NULL;
    row->unit = 0;
    if (!S_ISDIR(st->st_mode)) {
        if (st->st_size < 0) strcpy(row->size, "?");
        else format_size(row, (uintmax_t)st->st_size);
        if (!show_all) return 0;
        struct partial sum = {.folder = &sizes->root};
        int error = add_file_size(sizes, &sum, st);
        if (error) return error;
        if (UINTMAX_MAX - sizes->root.bytes < sum.total) return EOVERFLOW;
        sizes->root.bytes += sum.total;
    } else if (!strcmp(row->name, ".") || !strcmp(row->name, "..")) {
        if (row->name[1] == '\0') sizes->dot_row = index;
        strcpy(row->size, "-");
    } else {
        row->folder = malloc(sizeof(*row->folder));
        if (!row->folder) return ENOMEM;
        *row->folder = (struct folder){.device = st->st_dev, .inode = st->st_ino};
        sizes->folders++;
    }
    return 0;
}

// One local SOCK_SEQPACKET exchange per listing. A busy daemon must never
// prevent a live listing, and a partial reply must never alter a live sum.
static int ask_sized(uint64_t *packet, size_t keys) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || *runtime != '/') return 0;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/sized.sock", runtime);
    if (len < 0 || (size_t)len >= sizeof(addr.sun_path)) return 0;
    int sock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (sock < 0) return 0;
    struct ucred peer;
    socklen_t size = sizeof(peer);
    struct pollfd reply = {sock, POLLIN, 0};
    ssize_t request_bytes = (ssize_t)(8 + keys * 16);
    ssize_t reply_bytes = (ssize_t)(8 + keys * 8);
    memcpy(packet, "SIZED001", 8);
    int ok = connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
             !getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &peer, &size) &&
             peer.uid == geteuid() &&
             send(sock, packet, (size_t)request_bytes, MSG_NOSIGNAL) == request_bytes &&
             poll(&reply, 1, 10) == 1 && (reply.revents & POLLIN) &&
             recv(sock, packet, (size_t)reply_bytes, MSG_TRUNC) == reply_bytes &&
             !memcmp(packet, "SIZED001", 8);
    close(sock);
    return ok;
}

static int cached_sizes(int fd, struct row *rows, size_t count, struct sizes *sizes) {
    size_t keys = sizes->folders + 1;
    struct stat st;
    if (keys > 4096 || fstat(fd, &st) < 0) return 0;
    uint64_t *packet = malloc((1 + keys * 2) * sizeof(*packet));
    if (!packet) return 0;
    packet[1] = st.st_dev;
    packet[2] = st.st_ino;
    size_t pos = 3;
    for (size_t i = 0; i < count; i++) {
        struct folder *f = rows[i].folder;
        if (!f) continue;
        packet[pos++] = f->device;
        packet[pos++] = f->inode;
    }
    int ok = ask_sized(packet, keys);
    if (ok) {
        sizes->root.bytes = packet[1];
        pos = 2;
        for (size_t i = 0; i < count; i++) {
            if (rows[i].folder) rows[i].folder->bytes = packet[pos++];
        }
    }
    free(packet);
    return ok;
}

static void scan_folders(int fd, struct row *rows, size_t count, struct sizes *sizes) {
    if (!sizes->folders) return;
    if (!live && cached_sizes(fd, rows, count, sizes)) return;
    int workers = omp_get_max_threads();
    if (workers > MAX_WORKERS) workers = MAX_WORKERS;
    sizes->task_limit = workers > 1 ? 3 * workers : 0;

    // The implicit barrier waits for all subtree tasks before we print.
    #pragma omp parallel for num_threads(workers) schedule(dynamic, 1)
    for (size_t i = 0; i < count; i++) {
        struct folder *folder = rows[i].folder;
        if (!folder) continue;
        int child = openat(fd, rows[i].name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0) {
            folder->error = errno;
            continue;
        }
        struct ancestor root = {folder->device, folder->inode, NULL};
        scan_task(child, &root, sizes, folder);
    }
}

static int format_row(struct row *row, const char *name, const struct stat *st,
                      struct name_cache *cache) {
    row->user = cached_name(cache, USER, st->st_uid);
    row->group = cached_name(cache, GROUP, st->st_gid);
    if (!row->user || !row->group) return 1;

    strcpy(row->perms, "----------");
    permission_string(st->st_mode, row->perms);
    snprintf(row->links, sizeof(row->links), "%lu", (unsigned long)st->st_nlink);

    struct tm tm_info;
    if (!localtime_r(&st->st_mtime, &tm_info) ||
        !strftime(row->modified, sizeof(row->modified), "%b %d %H:%M", &tm_info))
        strcpy(row->modified, "?");

    row->name = strdup(name);
    return row->name == NULL;
}

static int display_mode(const char *arg, int automatic) {
    if (!arg || !strcmp(arg, "always")) return 1;
    if (!strcmp(arg, "never")) return 0;
    if (!strcmp(arg, "auto")) return automatic;
    return -1;
}

int main(int argc, char *argv[]) {
    enum { OPT_LIVE = 256, OPT_COLOR, OPT_ICONS };
    static const struct option options[] = {
        {"live", no_argument, NULL, OPT_LIVE},
        {"bytes", no_argument, NULL, 'b'},
        {"color", optional_argument, NULL, OPT_COLOR},
        {"icons", optional_argument, NULL, OPT_ICONS},
        {NULL, 0, NULL, 0}
    };
    const char *term = getenv("TERM");
    const char *no_color = getenv("NO_COLOR");
    int terminal = isatty(STDOUT_FILENO) && (!term || strcmp(term, "dumb"));
    int auto_color = terminal && !(no_color && *no_color);
    colors = auto_color;
    icons = terminal;
    int opt;

    while ((opt = getopt_long(argc, argv, "ab", options, NULL)) != -1) {
        switch (opt) {
            case 'a': show_all = 1; break;
            case 'b': raw_bytes = 1; break;
            case OPT_LIVE: live = 1; break;
            case OPT_COLOR: colors = display_mode(optarg, auto_color); break;
            case OPT_ICONS: icons = display_mode(optarg, terminal); break;
            default: colors = -1; break;
        }
        if (colors < 0 || icons < 0) {
            fprintf(stderr, "Usage: %s [-ab] [--live] [--color=auto|always|never] "
                            "[--icons=auto|always|never] [path]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    return listdir(optind < argc ? argv[optind] : ".") ? EXIT_FAILURE : EXIT_SUCCESS;
}

int listdir(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) {
        fprintf(stderr, "Opendir\n");
        return 1;
    }

    int status = 0;
    int link_error = 0;
    int size_error = 0;
    struct sizes sizes = {.dot_row = SIZE_MAX};
    struct row *rows = NULL;
    size_t count = 0, capacity = 0;
    struct widths widths = {0};
    measure_row(&widths, &header);

    struct name_cache cache = {0};
    tzset();
    for (size_t i = 0; i < SHARDS; i++) omp_init_lock(&sizes.links[i].lock);

    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) {
                perror(path);
                size_error = 1;
            }
            break;
        }
        if (!show_all && entry->d_name[0] == '.') continue;

        struct stat st;
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            perror(entry->d_name);
            size_error = 1;
            continue;
        }

        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 32;
            struct row *tmp = reallocarray(rows, capacity, sizeof(*rows));
            if (!tmp) {
                perror("reallocarray");
                status = 1;
                break;
            }
            rows = tmp;
        }

        struct row *row = &rows[count];
        if (format_row(row, entry->d_name, &st, &cache)) {
            fprintf(stderr, "Out of memory\n");
            status = 1;
            break;
        }
        int error = prepare_size(row, &st, &sizes, count);
        if (error) {
            fprintf(stderr, "Cannot calculate size of %s/%s: %s\n",
                    path, row->name, strerror(error));
            size_error = 1;
            strcpy(row->size, "?");
        }

        row->target = NULL;
        row->target_mode = 0;
        if (S_ISLNK(st.st_mode)) {
            row->target = read_link_target(dirfd(dir), row->name, st.st_size);
            if (!row->target) {
                perror(row->name);
                link_error = 1;
            } else if (colors || icons) {
                struct stat target;
                if (!fstatat(dirfd(dir), row->name, &target, 0))
                    row->target_mode = target.st_mode;
            }
        }
        count++;
    }
    if (!status) scan_folders(dirfd(dir), rows, count, &sizes);
    closedir(dir);
    for (size_t i = 0; i < SHARDS; i++) {
        omp_destroy_lock(&sizes.links[i].lock);
        free(sizes.links[i].slots);
    }
    for (size_t i = 0; i < count; i++) {
        struct row *row = &rows[i];
        struct folder *folder = row->folder;
        if (folder) {
            if (folder->error) {
                fprintf(stderr, "Cannot calculate size of %s/%s: %s\n",
                        path, row->name, strerror(folder->error));
                strcpy(row->size, "?");
                size_error = 1;
            } else {
                format_size(row, folder->bytes);
            }
            free(folder);
            row->folder = NULL;
        }
        measure_row(&widths, row);
    }
    // Reuse the walk of each child instead of scanning the tree again for ".".
    if (sizes.dot_row != SIZE_MAX) {
        struct row *dot = &rows[sizes.dot_row];
        if (size_error) strcpy(dot->size, "?");
        else format_size(dot, sizes.root.bytes);
        measure_row(&widths, dot);
    }

    if (!status && count > 1) {
        struct row *buffer = malloc((count / 2) * sizeof(*buffer));
        if (!buffer) {
            perror("malloc");
            status = 1;
        } else {
            merge_sort(rows, count, buffer);
            free(buffer);
        }
    }

    if (!status) {
        print_output(&widths, &header);
        for (size_t i = 0; i < count; i++)
            print_output(&widths, &rows[i]);
    }

    for (size_t i = 0; i < count; i++) {
        free(rows[i].name);
        free(rows[i].target);
    }
    free(rows);
    free_names(&cache);
    return status || link_error || size_error;
}

void permission_string(mode_t mode, char *perms) {
    if (S_ISDIR(mode)) perms[0] = 'd';
    else if (S_ISLNK(mode)) perms[0] = 'l';
    else if (S_ISBLK(mode)) perms[0] = 'b';
    else if (S_ISSOCK(mode)) perms[0] = 's';
    else if (S_ISFIFO(mode)) perms[0] = 'p';
    else perms[0] = '.';

    if (mode & S_IRUSR) perms[1] = 'r';
    if (mode & S_IWUSR) perms[2] = 'w';
    if (mode & S_IXUSR) perms[3] = 'x';
    if (mode & S_IRGRP) perms[4] = 'r';
    if (mode & S_IWGRP) perms[5] = 'w';
    if (mode & S_IXGRP) perms[6] = 'x';
    if (mode & S_IROTH) perms[7] = 'r';
    if (mode & S_IWOTH) perms[8] = 'w';
    if (mode & S_IXOTH) perms[9] = 'x';
}
