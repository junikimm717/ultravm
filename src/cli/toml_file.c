// SPDX-License-Identifier: GPL-2.0-only
// Reads and changes files in the format TOML, as far as fvm.toml needs it: sections with strings,
// and lists of strings.
#define _GNU_SOURCE
#include "toml_file.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fvm.h"

#define MAX_FILE_SIZE (1 << 20)
#define NAME_CHARACTERS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"

struct reader {
	struct toml_file *file;
	const char *next; // the text ends with a zero
	int line;
};

#define refuse(reader, ...)                                                                        \
	do {                                                                                       \
		fprintf(stderr, "fvm: %s, line %d: ", (reader)->file->path, (reader)->line);       \
		fprintf(stderr, __VA_ARGS__);                                                      \
		fputc('\n', stderr);                                                               \
		exit(EXIT_FVM_FAILED);                                                             \
	} while (0)

static void *get_memory(size_t size)
{
	void *memory = malloc(size);
	if (!memory)
		die("out of memory");
	return memory;
}

static void skip_spaces(struct reader *reader)
{
	reader->next += strspn(reader->next, " \t\r");
}

static void skip_comment(struct reader *reader)
{
	skip_spaces(reader);
	if (*reader->next == '#')
		reader->next += strcspn(reader->next, "\n");
}

static void skip_empty_lines(struct reader *reader)
{
	for (skip_comment(reader); *reader->next == '\n'; skip_comment(reader)) {
		reader->next++;
		reader->line++;
	}
}

static void end_line(struct reader *reader)
{
	skip_comment(reader);
	if (*reader->next && *reader->next != '\n')
		refuse(reader, "nothing may follow here, but there is '%.*s'",
		       (int)strcspn(reader->next, "\n"), reader->next);
}

static char unescape(struct reader *reader)
{
	switch (*reader->next++) {
	case '"':
		return '"';
	case '\\':
		return '\\';
	case 'n':
		return '\n';
	case 't':
		return '\t';
	default:
		refuse(reader, "after a \\, only \", \\, n and t are possible here. In '...', "
			       "it has no special meaning");
	}
}

static char *read_string(struct reader *reader)
{
	char quote = *reader->next;
	if (quote != '"' && quote != '\'')
		refuse(reader, "a text in quotes is needed, such as \"dev\"");
	reader->next++;
	size_t length = 0;
	char *text = get_memory(strcspn(reader->next, "\n") + 1);
	while (*reader->next != quote) {
		if (!*reader->next || *reader->next == '\n')
			refuse(reader, "the closing %c is missing", quote);
		char next = *reader->next++;
		text[length++] = next == '\\' && quote == '"' ? unescape(reader) : next;
	}
	reader->next++;
	text[length] = '\0';
	return text;
}

static char *read_name(struct reader *reader)
{
	if (*reader->next == '"' || *reader->next == '\'')
		return read_string(reader);
	size_t length = strspn(reader->next, NAME_CHARACTERS);
	if (!length)
		refuse(reader, "a name is needed, made of letters, digits, _ and -");
	char *name = strndup(reader->next, length);
	reader->next += length;
	return name;
}

static void read_list(struct reader *reader, struct toml_value *value)
{
	value->is_list = true;
	value->items = get_memory(TOML_MAX_ITEMS * sizeof(*value->items));
	reader->next++;
	for (;;) {
		skip_empty_lines(reader);
		if (*reader->next == ']')
			break;
		if (value->count == TOML_MAX_ITEMS)
			refuse(reader, "a list can have at most %d entries", TOML_MAX_ITEMS);
		value->items[value->count++] = read_string(reader);
		skip_empty_lines(reader);
		if (*reader->next == ',')
			reader->next++;
		else if (*reader->next != ']')
			refuse(reader, "a comma or ] is needed");
	}
	reader->next++;
}

static void read_value(struct reader *reader)
{
	struct toml_file *file = reader->file;
	if (!file->section_count)
		refuse(reader, "this has to come after the name of a setup, such as [build]");
	if (file->value_count == TOML_MAX_VALUES)
		refuse(reader, "too many settings: the limit is %d", TOML_MAX_VALUES);
	int section = file->section_count - 1;
	struct toml_value value = {.section = section, .line = reader->line};
	value.key = read_name(reader);
	if (toml_find(file, section, value.key))
		refuse(reader, "%s is there twice", value.key);
	skip_spaces(reader);
	if (*reader->next++ != '=')
		refuse(reader, "there is no = after %s", value.key);
	skip_spaces(reader);
	value.start = reader->next - file->text;
	if (*reader->next == '[') {
		read_list(reader, &value);
	} else {
		value.items = get_memory(sizeof(*value.items));
		value.items[value.count++] = read_string(reader);
	}
	value.end = reader->next - file->text;
	end_line(reader);
	file->values[file->value_count++] = value;
	file->sections[section].end = reader->next - file->text;
}

static void read_section(struct reader *reader)
{
	struct toml_file *file = reader->file;
	reader->next++;
	skip_spaces(reader);
	char *name = read_name(reader);
	skip_spaces(reader);
	if (*reader->next++ != ']')
		refuse(reader, "there is no ] after %s", name);
	if (toml_find_section(file, name) >= 0)
		refuse(reader, "[%s] is there twice", name);
	if (file->section_count == TOML_MAX_SECTIONS)
		refuse(reader, "too many setups: the limit is %d", TOML_MAX_SECTIONS);
	end_line(reader);
	file->sections[file->section_count++] =
	    (struct toml_section){name, reader->next - file->text};
}

static void load_text(struct toml_file *file)
{
	struct stat info = {0};
	int fd = open(file->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0 && errno != ENOENT)
		die("cannot open %s: %s", file->path, strerror(errno));
	if (fd >= 0 && (fstat(fd, &info) || !S_ISREG(info.st_mode)))
		die("%s is not an ordinary file", file->path);
	// It decides what VMs may do, and could be in a directory such as /tmp
	if (fd >= 0 && info.st_uid != getuid() && info.st_uid != 0)
		die("%s belongs to somebody else, so it is not used", file->path);
	if (info.st_size > MAX_FILE_SIZE)
		die("%s is too big", file->path);
	file->text = get_memory(info.st_size + 1);
	ssize_t length = fd < 0 ? 0 : read(fd, file->text, info.st_size);
	if (length < 0)
		die("cannot read %s: %s", file->path, strerror(errno));
	file->length = length;
	file->text[length] = '\0';
	if (strlen(file->text) != file->length)
		die("%s is not a text file", file->path);
	if (fd >= 0)
		close(fd);
}

void toml_read(struct toml_file *file)
{
	load_text(file);
	file->section_count = file->value_count = 0;
	struct reader reader = {file, file->text, 1};
	for (;;) {
		skip_empty_lines(&reader);
		if (!*reader.next)
			return;
		if (*reader.next == '[')
			read_section(&reader);
		else
			read_value(&reader);
	}
}

const struct toml_value *toml_find(const struct toml_file *file, int section, const char *key)
{
	for (int i = 0; i < file->value_count; i++) {
		if (file->values[i].section == section && !strcmp(file->values[i].key, key))
			return &file->values[i];
	}
	return NULL;
}

int toml_find_section(const struct toml_file *file, const char *name)
{
	for (int i = 0; i < file->section_count; i++) {
		if (!strcmp(file->sections[i].name, name))
			return i;
	}
	return -1;
}

// ---- changing

static void write_string(FILE *output, const char *text)
{
	fputc('"', output);
	for (; *text; text++) {
		if (*text == '\n')
			fputs("\\n", output);
		else if (*text == '\t')
			fputs("\\t", output);
		else if (*text == '"' || *text == '\\')
			fprintf(output, "\\%c", *text);
		else
			fputc(*text, output);
	}
	fputc('"', output);
}

// A list with several entries gets a line for each, so that changes to it are easy to compare.
static void write_value(FILE *output, char *const *items, int count, bool is_list)
{
	if (!is_list) {
		write_string(output, items[0]);
		return;
	}
	fputc('[', output);
	for (int i = 0; i < count; i++) {
		if (count > 1)
			fputs("\n    ", output);
		write_string(output, items[i]);
		if (count > 1)
			fputc(',', output);
	}
	fputs(count > 1 ? "\n]" : "]", output);
}

// Replaces a part of the text. Whoever reads the file sees the old or the new one, never a half.
static void replace_part(const struct toml_file *file, size_t start, size_t end, const char *text)
{
	char target[PATH_MAX], temporary[PATH_MAX + 16];
	struct stat info = {.st_mode = 0644};
	if (!realpath(file->path, target)) // it may be a link, which stays one
		snprintf(target, sizeof(target), "%s", file->path);
	stat(target, &info);
	snprintf(temporary, sizeof(temporary), "%s.%d", target, getpid());
	FILE *output = fopen(temporary, "wxe");
	if (!output)
		die("cannot write %s: %s", temporary, strerror(errno));
	fwrite(file->text, 1, start, output);
	fputs(text, output);
	fputs(file->text + end, output);
	fchmod(fileno(output), info.st_mode & 0777);
	bool is_written = !ferror(output);
	if (fclose(output) || !is_written || rename(temporary, target)) {
		int reason = errno;
		unlink(temporary);
		die("cannot write %s: %s", target, strerror(reason));
	}
}

void toml_add_section(const struct toml_file *file, const char *name, const char *key,
		      const char *value)
{
	char *text;
	size_t length;
	FILE *output = open_memstream(&text, &length);
	if (file->length)
		fputs(file->text[file->length - 1] == '\n' ? "\n" : "\n\n", output);
	else
		fputs("# How fvm runs the VMs of this directory. To see all settings: fvm show\n\n",
		      output);
	fprintf(output, "[%s]\n%s = ", name, key);
	write_string(output, value);
	fputc('\n', output);
	fclose(output);
	replace_part(file, file->length, file->length, text);
	free(text);
}

void toml_set(const struct toml_file *file, int section, const char *key, char *const *items,
	      int count, bool is_list)
{
	const struct toml_value *old = toml_find(file, section, key);
	size_t end = file->sections[section].end, length;
	char *text;
	FILE *output = open_memstream(&text, &length);
	if (!old)
		fprintf(output, "\n%s = ", key);
	write_value(output, items, count, is_list);
	fclose(output);
	replace_part(file, old ? old->start : end, old ? old->end : end, text);
	free(text);
}

void toml_remove(const struct toml_file *file, int section, const char *key)
{
	const struct toml_value *old = toml_find(file, section, key);
	if (!old)
		return;
	size_t start = old->start, end = old->end;
	while (start && file->text[start - 1] != '\n')
		start--;
	end += strcspn(file->text + end, "\n");
	replace_part(file, start, file->text[end] ? end + 1 : end, "");
}
