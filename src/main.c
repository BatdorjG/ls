#define _GNU_SOURCE
#include <omp.h>
#include <stdatomic.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pwd.h>
#include <grp.h>
#include <time.h>

static int show_all = 0;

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
};

static const struct row header = {
    "Permissions", "Link", "User", "Group", "Size", "Date Modified", "Name", NULL, NULL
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

static void print_output(const struct widths *w, const struct row *row) {
    printf("%-*s %*s %-*s %-*s %*s %-*s %s",
           w->perms, row->perms, w->links, row->links,
           w->user, row->user, w->group, row->group,
           w->size, row->size, w->modified, row->modified, row->name);
    if (row->target) printf(" -> %s", row->target);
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
    if (!S_ISDIR(st->st_mode)) {
        snprintf(row->size, sizeof(row->size), "%jd", (intmax_t)st->st_size);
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

static void scan_folders(int fd, struct row *rows, size_t count, struct sizes *sizes) {
    if (!sizes->folders) return;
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

int main(int argc, char *argv[]) {
    int opt;

    while((opt = getopt(argc, argv, "a")) != -1) {
        switch (opt) {
            case 'a': show_all = 1; break;
            default:
                fprintf(stderr, "Usage: %s [-a] [path]\n", argv[0]);
                return EXIT_FAILURE;
        }
    }

    const char *path = (optind < argc) ? argv[optind] : "."; 

    int r = listdir(path);
    if (!r) {
        return EXIT_SUCCESS;

    } else {
        return EXIT_FAILURE;
    }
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
        if (S_ISLNK(st.st_mode)) {
            row->target = read_link_target(dirfd(dir), row->name, st.st_size);
            if (!row->target) {
                perror(row->name);
                link_error = 1;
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
                snprintf(row->size, sizeof(row->size), "%ju", folder->bytes);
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
        else snprintf(dot->size, sizeof(dot->size), "%ju", sizes.root.bytes);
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
