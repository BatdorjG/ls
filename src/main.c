#include <dirent.h>
#include <fcntl.h>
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
};

static const struct row header = {
    "Permissions", "Link", "User", "Group", "Size", "Date Modified", "Name", NULL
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

static int format_row(struct row *row, const char *name, const struct stat *st,
                      struct name_cache *cache) {
    row->user = cached_name(cache, USER, st->st_uid);
    row->group = cached_name(cache, GROUP, st->st_gid);
    if (!row->user || !row->group) return 1;

    strcpy(row->perms, "----------");
    permission_string(st->st_mode, row->perms);
    snprintf(row->links, sizeof(row->links), "%lu", (unsigned long)st->st_nlink);
    snprintf(row->size, sizeof(row->size), "%ld", (long)st->st_size);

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
    struct row *rows = NULL;
    size_t count = 0, capacity = 0;
    struct widths widths = {0};
    measure_row(&widths, &header);

    struct name_cache cache = {0};
    tzset();
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!show_all && entry->d_name[0] == '.') continue;

        struct stat st;
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            perror(entry->d_name);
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
        row->target = NULL;
        if (S_ISLNK(st.st_mode)) {
            row->target = read_link_target(dirfd(dir), row->name, st.st_size);
            if (!row->target) {
                perror(row->name);
                link_error = 1;
            }
        }
        measure_row(&widths, row);
        count++;
    }
    closedir(dir);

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
    return status || link_error;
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
