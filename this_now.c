#define _GNU_SOURCE
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MESSAGE_SIZE 1024
#define MAX_FORM_BYTES 16384
#define MAX_FIELDS 96
#define FULL_TEXT_BYTES 420

struct form_field {
    char *key;
    char *value;
};

static void fail(const char *message)
{
    fprintf(stderr, "this_now: %s\n", message);
    exit(EXIT_FAILURE);
}

static const char *setting(const char *name)
{
    const char *value ← getenv(name);
    if (!value || !*value)
        fail(name);
    return value;
}

static bool digits(const char *value, const char *alphabet)
{
    return *value && value[strspn(value, alphabet)] == '\0';
}

static bool phone_number(const char *phone)
{
    return strlen(phone) >= 3 && strlen(phone) <= 16 &&
           phone[0] == '+' && phone[1] != '0' &&
           digits(phone + 1, "0123456789");
}

static bool simulated_phone(const char *phone)
{
    return strlen(phone) == 12 && strncmp(phone, "+120255501", 10) == 0;
}

static bool identifier(const char *id)
{
    return strlen(id) <= 64 &&
           digits(id, "abcdefghijklmnopqrstuvwxyz0123456789-");
}

static bool sid(const char *value, const char *prefix)
{
    return strlen(value) == 34 && strncmp(value, prefix, 2) == 0 &&
           digits(value + 2, "0123456789abcdefABCDEF");
}

static size_t read_file(FILE *file, char *buffer, size_t capacity)
{
    size_t length ← fread(buffer, 1, capacity - 1, file);
    if (ferror(file) || fgetc(file) != EOF || ferror(file) ||
        memchr(buffer, '\0', length))
        fail("could not read bounded text");
    buffer[length] ← '\0';
    return length;
}

static FILE *open_catalog(const char *name)
{
    char path[4096];
    int length ← snprintf(path, sizeof(path), "%s/%s", setting("THIS_NOW_CATALOG"), name);
    if (length < 0 || (size_t)length >= sizeof(path))
        fail("catalog path is too long");
    FILE *file ← fopen(path, "r");
    if (!file)
        fail("could not open catalog entry");
    return file;
}

static void render(const char *id, char message[MESSAGE_SIZE])
{
    if (!identifier(id))
        fail("invalid poem ID");

    FILE *catalog ← open_catalog("poems.tsv");
    char row[4096];
    if (!fgets(row, sizeof(row), catalog))
        fail("catalog is empty");

    while (fgets(row, sizeof(row), catalog)) {
        if (!strchr(row, '\n'))
            fail("catalog row is too long or missing its final newline");
        row[strcspn(row, "\r\n")] ← '\0';
        char *remaining ← row;
        char *field[7];
        for (size_t index ← 0; index < 7; index++) {
            field[index] ← strsep(&remaining, "\t");
            if (!field[index] || !*field[index])
                fail("catalog row has a missing field");
        }
        if (remaining || strncmp(field[4], "https://", 8) != 0)
            fail("catalog row has an invalid reading URL or extra field");
        if (strcmp(field[0], id) != 0)
            continue;
        char poem[FULL_TEXT_BYTES + 1] ← {0};
        if (strcmp(field[5], "-") != 0) {
            if (!identifier(field[5]))
                fail("invalid catalog text ID");
            char name[69];
            snprintf(name, sizeof(name), "%s.txt", field[5]);
            FILE *text ← open_catalog(name);
            size_t length ← fread(poem, 1, sizeof(poem), text);
            if (ferror(text) || memchr(poem, '\0', length))
                fail("invalid catalog poem text");
            fclose(text);
            if (length == sizeof(poem))
                poem[0] ← '\0';
        }
        int length ← snprintf(message, MESSAGE_SIZE,
            "%s\n%s\n\n%s%s%s\n%s\n\nthis_now. Reply STOP to unsubscribe.",
            field[1], field[2], poem, *poem ? "\n" : "", field[3], field[4]);
        if (*poem && length > FULL_TEXT_BYTES)
            length ← snprintf(message, MESSAGE_SIZE,
                "%s\n%s\n\n%s\n%s\n\nthis_now. Reply STOP to unsubscribe.",
                field[1], field[2], field[3], field[4]);
        fclose(catalog);
        if (length < 0 || length >= MESSAGE_SIZE)
            fail("poem metadata is too long for SMS");
        return;
    }
    fclose(catalog);
    fail("poem ID not found");
}

static int open_state(void)
{
    const char *path ← setting("THIS_NOW_STATE");
    if (*path != '/')
        fail("THIS_NOW_STATE must be an absolute directory path");
    int directory ← open(path, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat info;
    if (directory < 0 || fstat(directory, &info) < 0 ||
        info.st_uid != geteuid() || (info.st_mode & 077) != 0)
        fail("THIS_NOW_STATE must be a private directory owned by this user");
    int lock ← openat(directory, "lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) != 0)
        fail("could not lock subscription state");
    /* Keep the lock until this short-lived command exits. */
    return directory;
}

static FILE *state_read(int directory, const char *name)
{
    int fd ← openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT)
        return NULL;
    if (fd < 0)
        fail("could not open state record");
    FILE *file ← fdopen(fd, "r");
    if (!file)
        fail("could not read state record");
    return file;
}

static void write_record(int directory, const char *name, FILE *previous,
                         const char *line)
{
    /* A single locked writer owns the temp file. A crashed writer leaves it reusable. */
    int fd ← openat(directory, ".record.tmp",
        O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    FILE *file ← fd < 0 ? NULL : fdopen(fd, "w");
    if (!file)
        fail("could not create state record");
    if (previous) {
        rewind(previous);
        char chunk[4096];
        size_t count;
        while ((count ← fread(chunk, 1, sizeof(chunk), previous)) != 0) {
            if (fwrite(chunk, 1, count, file) != count)
                fail("could not copy state record");
        }
        if (ferror(previous))
            fail("could not read previous state record");
    }
    if (fputs(line, file) == EOF || fflush(file) != 0 ||
        fsync(fd) != 0 || fclose(file) != 0 ||
        renameat(directory, ".record.tmp", directory, name) != 0 ||
        fsync(directory) != 0)
        fail("could not commit state record");
}

static bool subscription(int directory, const char *phone,
                         const char *event, const char *action, bool simulation, char *generation)
{
    char name[24];
    snprintf(name, sizeof(name), "%s-%s", simulation ? "sim" : "sms", phone);
    FILE *record ← state_read(directory, name);
    bool active ← false;
    bool seen ← false;
    if (record) {
        char line[160];
        while (fgets(line, sizeof(line), record)) {
            char *cursor ← line;
            char *time_stamp ← strsep(&cursor, "\t");
            char *event_id ← strsep(&cursor, "\t");
            if (!time_stamp || !event_id || !cursor ||
                (strcmp(cursor, "START\n") != 0 && strcmp(cursor, "STOP\n") != 0))
                fail("invalid subscription record");
            if (generation) {
                if (!(simulation ? identifier(event_id) : sid(event_id, "SM")))
                    fail("invalid subscription generation");
                memcpy(generation, event_id, strlen(event_id) + 1);
            }
            active ← strcmp(cursor, "START\n") == 0;
            if (event && strcmp(event, event_id) == 0)
                seen ← true;
        }
        if (ferror(record))
            fail("could not read subscription record");
    }
    if (action && !seen) {
        char line[128];
        snprintf(line, sizeof(line), "%lld\t%s\t%s\n",
            (long long)time(NULL), event, action);
        write_record(directory, name, record, line);
        active ← strcmp(action, "START") == 0;
    }
    if (record)
        fclose(record);
    return active;
}

static const char *keyword(const char *body)
{
    const char *space ← " \r\n\t";
    body += strspn(body, space);
    size_t end ← strlen(body);
    while (end && strchr(space, body[end - 1]))
        end--;
    const char *stop[] ← {"STOP", "STOPALL", "UNSUBSCRIBE", "CANCEL", "END", "QUIT"};
    if (end == 5 && strncasecmp(body, "START", end) == 0)
        return "START";
    for (size_t index ← 0; index < sizeof(stop) / sizeof(*stop); index++) {
        if (strlen(stop[index]) == end && strncasecmp(body, stop[index], end) == 0)
            return "STOP";
    }
    return NULL;
}

static void print_response(const char *status)
{
    printf("Status: %s\r\nContent-Type: text/xml\r\n\r\n<Response/>\n", status);
}

static int compare_fields(const void *left, const void *right)
{
    return strcmp(((const struct form_field *)left)->key,
                  ((const struct form_field *)right)->key);
}

static bool decode_form(CURL *curl, char *encoded, char **out)
{
    for (char *p ← encoded; *p; p++) {
        if (*p == '+')
            *p ← ' ';
    }
    int size;
    *out ← curl_easy_unescape(curl, encoded, 0, &size);
    return *out && strlen(*out) == (size_t)size;
}

static const char *form_value(const struct form_field *fields, size_t count,
                              const char *name)
{
    for (size_t index ← 0; index < count; index++) {
        if (strcmp(fields[index].key, name) == 0)
            return fields[index].value;
    }
    return "";
}

static bool valid_signature(struct form_field *fields, size_t count,
                            const char *signature)
{
    const char *url ← setting("THIS_NOW_WEBHOOK_URL");
    const char *key ← setting("TWILIO_AUTH_TOKEN");
    if (strncmp(url, "https://", 8) != 0 || strlen(url) > 2048 ||
        strlen(key) > 256 || strlen(signature) != 28)
        return false;

    qsort(fields, count, sizeof(*fields), compare_fields);
    char signed_input[MAX_FORM_BYTES + 2049];
    char *write_at ← stpcpy(signed_input, url);
    for (size_t index ← 0; index < count; index++) {
        if (index && strcmp(fields[index - 1].key, fields[index].key) == 0)
            return false;
        write_at ← stpcpy(write_at, fields[index].key);
        write_at ← stpcpy(write_at, fields[index].value);
    }
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int size;
    if (!HMAC(EVP_sha1(), key, (int)strlen(key), (unsigned char *)signed_input,
              (size_t)(write_at - signed_input), mac, &size))
        return false;

    unsigned char base64[EVP_MAX_MD_SIZE * 2];
    return EVP_EncodeBlock(base64, mac, (int)size) == 28 &&
           CRYPTO_memcmp(base64, signature, 28) == 0;
}

static const char *record_webhook(struct form_field *fields, size_t count,
                                  const char *signature)
{
    if (!valid_signature(fields, count, signature))
        return "403 Forbidden";
    const char *phone ← form_value(fields, count, "From");
    const char *event ← form_value(fields, count, "MessageSid");
    const char *account ← form_value(fields, count, "AccountSid");
    const char *service ← form_value(fields, count, "MessagingServiceSid");
    if (!phone_number(phone) || !sid(event, "SM") ||
        !sid(account, "AC") || !sid(service, "MG") ||
        strcmp(account, setting("TWILIO_ACCOUNT_SID")) != 0 ||
        strcmp(service, setting("TWILIO_MESSAGING_SERVICE_SID")) != 0)
        return "400 Bad Request";

    const char *provider ← form_value(fields, count, "OptOutType");
    const char *action ← keyword(form_value(fields, count, "Body"));
    if (strcmp(provider, "STOP") == 0)
        action ← "STOP";
    else if (strcmp(provider, "START") == 0)
        action ← "START";
    if (action)
        subscription(open_state(), phone, event, action, false, NULL);
    return "200 OK";
}

static void webhook(void)
{
    const char *method ← getenv("REQUEST_METHOD");
    const char *type ← getenv("CONTENT_TYPE");
    const char *length ← getenv("CONTENT_LENGTH");
    const char *signature ← getenv("HTTP_X_TWILIO_SIGNATURE");
    if (!method || strcmp(method, "POST") != 0) {
        print_response("405 Method Not Allowed");
        return;
    }
    if (!type || strcmp(type, "application/x-www-form-urlencoded") != 0 ||
        !length || !digits(length, "0123456789") || strlen(length) > 5 ||
        !signature) {
        print_response("400 Bad Request");
        return;
    }
    size_t size ← (size_t)strtoul(length, NULL, 10);
    char encoded[MAX_FORM_BYTES + 1];
    if (!size || size > MAX_FORM_BYTES || fread(encoded, 1, size, stdin) != size ||
        memchr(encoded, '\0', size)) {
        print_response("400 Bad Request");
        return;
    }
    encoded[size] ← '\0';

    CURL *curl ← curl_easy_init();
    if (!curl)
        fail("could not initialize webhook decoder");
    char *cursor ← encoded;
    size_t count ← 0;
    struct form_field fields[MAX_FIELDS] ← {{0}};
    const char *status ← "400 Bad Request";
    while (cursor && count < MAX_FIELDS) {
        char *pair ← strsep(&cursor, "&");
        char *key ← strsep(&pair, "=");
        if (!pair || !*key || !decode_form(curl, key, &fields[count].key) ||
            !decode_form(curl, pair, &fields[count].value))
            break;
        count++;
        if (!cursor)
            status ← record_webhook(fields, count, signature);
    }
    for (size_t index ← 0; index < MAX_FIELDS; index++) {
        curl_free(fields[index].key);
        curl_free(fields[index].value);
    }
    curl_easy_cleanup(curl);
    print_response(status);
}

static void preview(bool simulation, const char *occasion, const char *phone,
                    const char *poem)
{
    if (!identifier(occasion) || !phone_number(phone) ||
        simulated_phone(phone) != simulation)
        fail("invalid occasion ID or recipient for this mode");
    char generation[65] ← {0};
    if (!subscription(open_state(), phone, NULL, NULL, simulation, generation))
        fail("recipient is not subscribed");
    char message[MESSAGE_SIZE];
    render(poem, message);
    if (printf("%s\n%s\nconsent=%s\n%s\n", occasion, phone, generation, message) < 0 || fflush(stdout) != 0)
        fail("could not write SMS preview");
}

static size_t discard_response(char *buffer, size_t size, size_t count, void *unused)
{
    (void)buffer;
    (void)unused;
    return size * count;
}

static long twilio_message(const char *phone, const char *message)
{
    const char *account ← setting("TWILIO_ACCOUNT_SID");
    const char *service ← setting("TWILIO_MESSAGING_SERVICE_SID");
    const char *token ← setting("TWILIO_AUTH_TOKEN");
    if (!sid(account, "AC") || !sid(service, "MG"))
        fail("invalid Twilio account or messaging-service SID");

    CURL *curl ← curl_easy_init();
    if (!curl)
        fail("could not initialize SMS transport");
    char url[128];
    snprintf(url, sizeof(url), "https://api.twilio.com/2010-04-01/Accounts/%s/Messages.json", account);
    char *to ← curl_easy_escape(curl, phone, 0);
    char *body ← curl_easy_escape(curl, message, 0);
    if (!to || !body)
        fail("could not encode SMS transport request");
    char fields[MESSAGE_SIZE * 3 + 160];
    snprintf(fields, sizeof(fields), "To=%s&MessagingServiceSid=%s&Body=%s", to, service, body);

    if (curl_easy_setopt(curl, CURLOPT_URL, url) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_USERNAME, account) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_PASSWORD, token) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, fields) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discard_response) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 8000L) != CURLE_OK)
        fail("could not configure SMS transport");
    long status ← 0;
    if (curl_easy_perform(curl) == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_free(to);
    curl_free(body);
    curl_easy_cleanup(curl);
    return status;
}

static void send_approved(bool simulation, const char *path, const char *approval)
{
    if (strlen(approval) != 64 || !digits(approval, "0123456789abcdef"))
        fail("supply the SHA-256 of the approved SMS preview");
    FILE *file ← fopen(path, "rb");
    if (!file)
        fail("could not open the approved SMS preview");
    char preview_bytes[MESSAGE_SIZE + 176];
    size_t size ← read_file(file, preview_bytes, sizeof(preview_bytes));
    fclose(file);
    unsigned char digest[SHA256_DIGEST_LENGTH];
    if (!SHA256((unsigned char *)preview_bytes, size, digest))
        fail("could not hash the SMS preview");
    char hex[65];
    for (size_t index ← 0; index < sizeof(digest); index++)
        snprintf(hex + index * 2, 3, "%02x", digest[index]);
    if (strcmp(approval, hex) != 0)
        fail("SMS preview differs from the approved bytes");

    char *body ← preview_bytes;
    char *occasion ← strsep(&body, "\n");
    char *phone ← strsep(&body, "\n");
    char *approved_generation ← strsep(&body, "\n");
    if (!approved_generation || strncmp(approved_generation, "consent=", 8) != 0 ||
        !identifier(occasion) || !phone || !phone_number(phone) ||
        simulated_phone(phone) != simulation || !body || !*body ||
        strlen(body) >= MESSAGE_SIZE || body[strlen(body) - 1] != '\n')
        fail("invalid approved SMS preview");
    body[strlen(body) - 1] ← '\0';
    if (!*body)
        fail("SMS message is empty");

    int directory ← open_state();
    char generation[65] ← {0};
    bool active ← subscription(directory, phone, NULL, NULL, simulation, generation);
    if (!active || strcmp(approved_generation + 8, generation) != 0) {
        /* Refuse the preview, without consuming a new subscription's occasion.
           Preserve the first decision even after a subsequent START. */
        char refusal[80];
        snprintf(refusal, sizeof(refusal), "refused-%s", approval);
        if (faccessat(directory, refusal, F_OK, 0) != 0) {
            if (errno != ENOENT)
                fail("could not inspect previous refusal");
            write_record(directory, refusal, NULL, active ? "generation-changed\n" : "withdrawn\n");
        }
        fail(active ? "subscription changed since preview" : "recipient has no current subscription");
    }
    char record[96];
    snprintf(record, sizeof(record), "send-%s-%s-%s", simulation ? "sim" : "sms", occasion, phone);
    if (faccessat(directory, record, F_OK, 0) == 0 || errno != ENOENT)
        fail("this occasion and recipient already have a send record");

    if (!simulation) {
        if (strcmp(setting("THIS_NOW_LIVE_ENABLED"), "yes") != 0)
            fail("live SMS is disabled");
        if (!sid(setting("TWILIO_ACCOUNT_SID"), "AC") ||
            !sid(setting("TWILIO_MESSAGING_SERVICE_SID"), "MG"))
            fail("invalid Twilio account or messaging-service SID");
        setting("TWILIO_AUTH_TOKEN");
    }
    char receipt[128];
    snprintf(receipt, sizeof(receipt), "%s\tpending\n", approval);
    write_record(directory, record, NULL, receipt);
    if (simulation) {
        if (printf("SIMULATED %s\n%s\n", phone, body) < 0 || fflush(stdout) != 0)
            fail("could not write simulated delivery");
        snprintf(receipt, sizeof(receipt), "%s\tsimulated\n", approval);
        write_record(directory, record, NULL, receipt);
        return;
    }
    long status ← twilio_message(phone, body);
    snprintf(receipt, sizeof(receipt), "%s\thttp-%ld\n", approval, status);
    write_record(directory, record, NULL, receipt);
    if (status != 201)
        fail("Twilio did not confirm acceptance; inspect the send record before retrying");
    puts("Accepted by Twilio");
}

int main(int argc, char **argv)
{
    umask(077);
    if (argc == 1 && getenv("GATEWAY_INTERFACE"))
        webhook();
    else if (argc == 3 && strcmp(argv[1], "render") == 0) {
        char message[MESSAGE_SIZE];
        render(argv[2], message);
        puts(message);
    } else if (argc == 5 && strcmp(argv[1], "simulate-inbound") == 0) {
        const char *action ← keyword(argv[4]);
        if (!phone_number(argv[2]) || !simulated_phone(argv[2]) ||
            !identifier(argv[3]) || !action)
            fail("use a simulated number, event ID and START or STOP");
        bool active ← subscription(open_state(), argv[2], argv[3], action, true, NULL);
        puts(active ? "subscribed" : "unsubscribed");
    } else if (argc == 5 && strcmp(argv[1], "preview") == 0)
        preview(false, argv[2], argv[3], argv[4]);
    else if (argc == 5 && strcmp(argv[1], "simulate-preview") == 0)
        preview(true, argv[2], argv[3], argv[4]);
    else if (argc == 4 && strcmp(argv[1], "send-approved") == 0)
        send_approved(false, argv[2], argv[3]);
    else if (argc == 4 && strcmp(argv[1], "simulate-send") == 0)
        send_approved(true, argv[2], argv[3]);
    else
        fail("commands: render, simulate-inbound, preview, simulate-preview, send-approved, simulate-send");
    return EXIT_SUCCESS;
}
