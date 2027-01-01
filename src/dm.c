#include "dm.h"
#include "log.h"
#include "util.h"
#include "ascii.h"
#include <curl/system.h>
#include <math.h>
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <parg/parg.h>
#include <curl/curl.h>
#include <curl/easy.h>
#include <curl/multi.h>

int main(int argc, char *argv[])
{
        int retval = EXIT_FAILURE;
        int optend = parg_reorder(argc, argv, OPTION_STRING, NULL);

        FILE *input_file = NULL;

        CURLcode res_init;

        struct dm_context ctx;
        struct dm_download download;
        struct parg_state ps;

        exec_name = base_path(argv[0]);

        if (dm_context_init(&ctx, INPUT_CLI) != DM_OK)
                goto out;

        if (dm_download_init(&download) != DM_OK)
                goto out_ctx_cleanup;

        if (dm_validate_argc(argc) != DM_OK)
                goto out_dl_cleanup;

        parg_init(&ps);

        dm_parse_args(&ctx, &download, &ps, optend, argv, OPTION_STRING);
        if (dm_validate_args(&ctx, (size_t)ps.optind, argc) != DM_OK)
                goto out_dl_cleanup;

        res_init = curl_global_init(CURL_GLOBAL_ALL);
        if (res_init != CURLE_OK)
                goto out_dl_cleanup;

        if (ctx.input_method == INPUT_CLI) {
                if (dm_input_cli(&download, (size_t)ps.optind, argc, argv) != DM_OK)
                        goto out_curl_cleanup;
        } else {
                input_file = fopen(ctx.input_filepath, FILE_MODE_READ_BINARY);
                if (!input_file) {
                        LOG_FATAL(strerror(errno));
                        goto out_curl_cleanup;
                }

                if (dm_input_file(&ctx, &download, input_file) != DM_OK)
                        goto out_curl_cleanup;

                if (input_file)
                        fclose(input_file);
        }

        if (dm_download_perform(&ctx, &download) != DM_OK) {
                goto out_curl_cleanup;
        }

        if (download.mode == DOWNLOAD_ASYNC) {
                printf("\033[u");
                printf("\033[%zuB\r", download.transfer_count);
        }

        retval = EXIT_SUCCESS;

out_curl_cleanup:
        curl_global_cleanup();
out_dl_cleanup:
        dm_download_cleanup(&download);
out_ctx_cleanup:
        dm_context_cleanup(&ctx);
out:
        return retval;
}

size_t dm_header_cb(char *buffer,
                size_t size,
                size_t nitems,
                void *userdata)
{
        struct dm_download *download = userdata;

        char *buf_end;

        size_t len;
        char *filename = memmem(buffer,
                        nitems,
                        HEADER_FILENAME_KEY,
                        strlen(HEADER_FILENAME_KEY));

        if (filename) {
                filename += strlen(HEADER_FILENAME_KEY);
                buf_end = buffer + size * nitems - 2;
                len = (size_t)(buf_end - filename);

                download->server_filename = strndup(filename, len);
        }

        return size * nitems;
}

int dm_progress_cb(void *clientp,
                curl_off_t dltotal,
                curl_off_t dlnow,
                curl_off_t ultotal,
                curl_off_t ulnow)
{
        struct dm_download *download;
        struct dm_transfer *transfer = clientp;
        if (!transfer)
                return 0;

        (void)ultotal;
        (void)ulnow;

        transfer->stats.dltotal = dltotal;
        transfer->stats.dlnow = dlnow;
        curl_easy_getinfo(transfer->easy,
                        CURLINFO_SPEED_DOWNLOAD_T,
                        &transfer->stats.dlspeed);
        transfer->update_log = true;

        download = transfer->download;

        dm_log_download(download);

        return 0;
}

size_t dm_data_cb(char *buffer, size_t size, size_t nmemb, void *userp)
{
        FILE *file = userp;

        if (!userp)
                return 0;

        /*
         * Pass 1 as the element size so fwrite's return value
         * aligns with libcurl's expectations of bytes written.
         */
        return fwrite(buffer, 1, size * nmemb, file);
}

int dm_context_init(struct dm_context *ctx, int input_method)
{
        int retval = -DM_FAIL;

        if (!ctx)
                goto out;

        ctx->input_method = input_method;
        ctx->input_filepath = NULL;
        ctx->dirpath = NULL;

        retval = DM_OK;

out:
        return retval;
}

void dm_context_cleanup(struct dm_context *ctx)
{
        free(ctx->input_filepath);
        free(ctx->dirpath);
}

int dm_download_init(struct dm_download *download)
{
        int retval = -DM_FAIL;

        if (!download)
                goto out;

        download->mode = DOWNLOAD_ASYNC;
        download->url = NULL;
        download->transfer = NULL;
        download->server_filename = NULL;
        download->filename = NULL;
        download->filepath = NULL;
        download->download_count = 0;
        download->log_anchor_saved = false;
        download->no_progress = false;

        retval = DM_OK;

out:
        return retval;
}

void dm_download_cleanup(struct dm_download *download)
{
        for (size_t i = 0; i < download->download_count; i++)
                free(download->filepath[i]);

        free(download->filepath);

        for (size_t i = 0; i < download->download_count; i++)
                free(download->filename[i]);

        free(download->filename);

        for (size_t i = 0; i < download->download_count; i++)
                free(download->url[i]);

        free(download->url);
}

int dm_download_perform(struct dm_context *ctx, struct dm_download *download)
{
        int retval = -DM_FAIL;

        size_t size;
        char *temp;

        for (size_t i = 0; i < download->download_count; i++) {
                const char *dir = ctx->dirpath ? ctx->dirpath : "";

                size = strlen(dir) + strlen(download->filename[i]) + 1;
                temp = malloc(size);
                if (!temp)
                        goto out;

                strcpy(temp, dir);
                strcat(temp, download->filename[i]);

                download->filepath[i] = temp;
        }

        if (download->mode == DOWNLOAD_ASYNC) {
                if (dm_download_async(download) != DM_OK)
                        goto out;
        } else {
                if (dm_download_sync(download) != DM_OK)
                        goto out;
        }

        for (size_t i = 0; i < download->download_count; i++) {
                if (download->server_filename) {
                        if (strcmp(download->filename[i], download->server_filename) != 0) {
                                size = strlen(ctx->dirpath) + strlen(download->server_filename) + 1;
                                temp = malloc(size);
                                if (!temp)
                                        goto out;

                                strcpy(temp, ctx->dirpath);
                                strcat(temp, download->server_filename);

                                if (rename(download->filepath[i], temp) < 0)
                                        goto out;

                                free(temp);
                        }

                        free(download->server_filename);
                        download->server_filename = NULL;
                }
        }


        retval = DM_OK;

out:
        return retval;
}

static CURLcode dm_configure_easy(struct dm_transfer *transfer)
{
        CURLcode res;

#define SETOPT(option, value)                                          \
        do {                                                           \
                res = curl_easy_setopt(transfer->easy, option, value); \
                if (res != CURLE_OK)                                   \
                        return res;                                    \
        } while (0)

        SETOPT(CURLOPT_ERRORBUFFER, transfer->error);
        SETOPT(CURLOPT_WRITEFUNCTION, dm_data_cb);
        SETOPT(CURLOPT_WRITEDATA, transfer->file);

        SETOPT(CURLOPT_HEADERFUNCTION, dm_header_cb);
        SETOPT(CURLOPT_HEADERDATA, transfer->download);

        SETOPT(CURLOPT_XFERINFOFUNCTION, dm_progress_cb);
        SETOPT(CURLOPT_XFERINFODATA, transfer);

        SETOPT(CURLOPT_NOPROGRESS,
                        (long)transfer->download->no_progress);
        SETOPT(CURLOPT_LOW_SPEED_LIMIT, LOW_SPEED_LIMIT_FLAG);
        SETOPT(CURLOPT_LOW_SPEED_TIME, LOW_SPEED_TIME_FLAG);
        SETOPT(CURLOPT_FOLLOWLOCATION, FOLLOWLOCATION_FLAG);

        SETOPT(CURLOPT_URL,
                        transfer->download->url[transfer->idx]);

#undef SETOPT

        return CURLE_OK;
}

int dm_download_sync(struct dm_download *download)
{
        int retval = -DM_FAIL;
        CURLcode res;

        struct dm_transfer *transfer;

        if (!download || !download->download_count)
                goto out;

        download->transfer_count = 1;
        download->transfer = calloc(download->transfer_count, sizeof *download->transfer);
        if (!download->transfer)
                goto out;

        transfer = download->transfer;
        transfer->easy = curl_easy_init();
        if (!transfer->easy)
                goto out_transfer_cleanup;

        transfer->download = download;
        transfer->log_rendered = false;

        for (size_t i = 0; i < download->download_count; i++) {
                transfer->idx = i;

                transfer->file = fopen(download->filepath[i],
                                FILE_MODE_WRITE_BINARY);
                if (!transfer->file) {
                        snprintf(transfer->error, sizeof transfer->error,
                                        "%s", strerror(errno));
                        goto out_curl_cleanup;
                }

                res = dm_configure_easy(transfer);
                if (res != CURLE_OK)
                        goto out_file_cleanup;

                transfer->result = curl_easy_perform(transfer->easy);

                fclose(transfer->file);
                transfer->file = NULL;

                retval = DM_OK;

                if (transfer->result != CURLE_OK) {
                        retval = -DM_FAIL;
                        LOG_ERROR_VA("download %zu out of %zu failed: %s",
                                        transfer->idx + 1,
                                        transfer->download->download_count,
                                        transfer->error);
                }
        }

out_file_cleanup:
        if (transfer->file)
                fclose(transfer->file);
out_curl_cleanup:
        curl_easy_cleanup(transfer->easy);
out_transfer_cleanup:
        free(transfer);
        transfer = NULL;
        download->transfer = NULL;
out:
        return retval;
}

int dm_download_async(struct dm_download *download)
{
        int retval = -DM_FAIL;
        int numfds, msgs_left;

        CURLM *multi = NULL;
        CURLMsg *msg;
        CURLcode res;
        CURLMcode res_multi;

        int still_running = 0;
        size_t completed = 0;

        if (!download || !download->download_count)
                goto out;

        download->transfer_count = download->download_count;
        download->transfer = calloc(download->transfer_count,
                        sizeof *download->transfer);
        if (!download->transfer)
                goto out;

        multi = curl_multi_init();
        if (!multi)
                goto out_transfer_cleanup;

        for (size_t i = 0; i < download->transfer_count; i++) {
                struct dm_transfer *transfer = &download->transfer[i];

                transfer->log_rendered = false;
                transfer->download = download;
                transfer->idx = i;

                transfer->easy = curl_easy_init();
                if (!transfer->easy)
                        goto out_multi_cleanup;
                transfer->file = fopen(download->filepath[i],
                                FILE_MODE_WRITE_BINARY);
                if (!transfer->file) {
                        snprintf(transfer->error,
                                        sizeof transfer->error,
                                        "%s", strerror(errno));
                        goto out_multi_cleanup;
                }

                res = dm_configure_easy(transfer);
                if (res != CURLE_OK)
                        goto out_multi_cleanup;

                res_multi = curl_multi_add_handle(multi,
                                transfer->easy);
                if (res_multi != CURLM_OK)
                        goto out_multi_cleanup;

                transfer->added = true;
        }

        for (;;) {
                res_multi = curl_multi_perform(multi,
                                &still_running);
                if (res_multi != CURLM_OK)
                        goto out_multi_cleanup;

                while ((msg = curl_multi_info_read(multi, &msgs_left))) {
                        if (msg->msg != CURLMSG_DONE)
                                continue;

                        for (size_t i = 0; i < download->transfer_count; i++) {
                                struct dm_transfer *transfer =
                                        &download->transfer[i];

                                if (transfer->easy != msg->easy_handle)
                                        continue;

                                transfer->result = msg->data.result;
                                completed++;
                                break;
                        }
                }

                if (!still_running)
                        break;

                res_multi = curl_multi_poll(multi,
                                NULL, 0, 1000, &numfds);
                if (res_multi != CURLM_OK)
                        goto out_multi_cleanup;
        }

        if (completed == download->transfer_count) {
                retval = DM_OK;

                for (size_t i = 0; i < download->transfer_count; i++) {
                        if (download->transfer[i].result != CURLE_OK) {
                                retval = -DM_FAIL;
                                break;
                        }
                }
        }

out_multi_cleanup:
        for (size_t i = 0; i < download->transfer_count; i++) {
                struct dm_transfer *transfer = &download->transfer[i];

                if (transfer && retval != DM_OK)
                        LOG_ERROR_VA("download %zu out of %zu failed: %s",
                                        transfer->idx + 1,
                                        transfer->download->download_count,
                                        transfer->error);

                if (transfer->added) {
                        curl_multi_remove_handle(multi, transfer->easy);
                        transfer->added = false;
                }

                if (transfer->easy) {
                        curl_easy_cleanup(transfer->easy);
                        transfer->easy = NULL;
                }

                if (transfer->file) {
                        fclose(transfer->file);
                        transfer->file = NULL;
                }
        }

        curl_multi_cleanup(multi);

out_transfer_cleanup:
        free(download->transfer);
        download->transfer = NULL;

out:
        return retval;
}

int dm_parse_args(struct dm_context *ctx,
                struct dm_download *download,
                struct parg_state *ps,
                int argc,
                char *argv[],
                const char *optstr)
{
        int retval = -DM_FAIL;

        if (!ctx || !download || !ps)
                goto out;

        int opt;
        size_t optarg_len, new_size;
        bool slash;

        int long_opt_idx = 0;
        struct parg_option long_opt[] = {
                {"help", PARG_NOARG, NULL, 'h'},
                {"version", PARG_NOARG, NULL, 'v'},
                {"dir", PARG_REQARG, NULL, 'd'},
                {"directory", PARG_REQARG, NULL, 'd'},
                {"input", PARG_REQARG, NULL, 'i'},
                {"sync", PARG_NOARG, NULL, OPT_SYNC},
                {"silent", PARG_NOARG, NULL, OPT_SILENT}
        };

        while ((opt = parg_getopt_long(ps,
                                        argc,
                                        argv,
                                        optstr,
                                        long_opt,
                                        &long_opt_idx)) != -1) {
                switch (opt) {
                        case 'v':
                                dm_log_version();
                                retval = DM_OK;
                                goto out;

                        case 'h':
                                dm_log_help();
                                retval = DM_OK;
                                goto out;

                        case 'd':
                                if (ctx->dirpath) {
                                        LOG_ERROR("destination directory already specified.");
                                        goto out;
                                }

                                optarg_len = strlen(ps->optarg);

                                if (optarg_len == 0) {
                                        LOG_ERROR("path argument cannot be empty.");
                                        goto out;
                                }

                                slash = ps->optarg[optarg_len - 1] == '/';

                                if (slash) {
                                        ctx->dirpath = strdup(ps->optarg);
                                } else {
                                        new_size = optarg_len + 2;

                                        ctx->dirpath = malloc(new_size);
                                        if (ctx->dirpath) {
                                                memcpy(ctx->dirpath,
                                                                ps->optarg,
                                                                optarg_len);
                                                ctx->dirpath[new_size - 2] = '/';
                                                ctx->dirpath[new_size - 1] = '\0';
                                        }
                                }

                                if (!ctx->dirpath)
                                        goto out;

                                break;

                        case 'i':
                                if (ctx->input_filepath) {
                                        LOG_ERROR("input file already specified.");
                                        goto out;
                                }

                                ctx->input_method = INPUT_FILE;

                                ctx->input_filepath = strdup(ps->optarg);
                                if (!ctx->input_filepath)
                                        goto out;

                                break;

                        case OPT_SYNC:
                                download->mode = DOWNLOAD_SYNC;
                                break;

                        case OPT_SILENT:
                                download->no_progress = true;
                                break;

                        case ':':
                                LOG_ERROR_VA("'%c' option requires a value.",
                                                ps->optopt);
                                goto out;

                        case '?':
                                LOG_ERROR_VA("unknown option: '%c'.",
                                                ps->optopt);
                                goto out;

                        default:
                                LOG_ERROR("unknown parsing error.");
                                goto out;
                }
        }

        retval = DM_OK;
out:
        return retval;
}

int dm_validate_argc(int argc)
{
        int retval = -DM_FAIL;

        if (argc < MIN_ARGC) {
                dm_log_usage();
                goto out;
        }

        retval = DM_OK;

out:
        return retval;
}

int dm_validate_args(struct dm_context *ctx, size_t arg_start_idx, int argc)
{
        int retval = -DM_FAIL;

        if (arg_start_idx >= (size_t)argc && ctx->input_method != INPUT_FILE) {
                dm_log_help();
                goto out;
        }

        retval = DM_OK;

out:
        return retval;
}

int dm_input_cli(struct dm_download *download,
                size_t arg_start_idx,
                int argc,
                char *argv[])
{
        int retval = -DM_FAIL;

        download->download_count = (size_t)argc - arg_start_idx;

        download->url = calloc(download->download_count, sizeof *download->url);
        if (!download->url) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        download->filename = calloc(download->download_count, sizeof *download->filename);
        if (!download->filename) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        download->filepath = calloc(download->download_count, sizeof *download->filepath);
        if (!download->filepath) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        for (size_t i = 0; i < download->download_count; i++) {
                download->url[i] = strdup(argv[arg_start_idx + i]);

                download->filename[i] = strdup(base_path(download->url[i]));
        }

        retval = 0;

out:
        return retval;
}

int dm_input_file(struct dm_context *ctx,
                struct dm_download *download,
                FILE *input_file)
{
        int retval = -DM_FAIL;

        char *temp;
        size_t url_cap = DYN_ARR_BASE_CAP;

        download->url = calloc(url_cap, sizeof *download->url);
        if (!download->url) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        download->filename = calloc(url_cap, sizeof *download->filename);
        if (!download->filename) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        download->filepath = calloc(url_cap, sizeof *download->filepath);
        if (!download->filepath) {
                LOG_FATAL(strerror(errno));
                goto out;
        }

        while (fgets(ctx->input_buf, INPUT_BUF_SIZE, input_file)) {
                temp = strrchr(ctx->input_buf, '\n');
                *temp = '\0';

                if (download->download_count >= url_cap) {
                        url_cap *= DYN_ARR_GROWTH_FACT;

                        temp = realloc(download->url, url_cap * sizeof *download->url);
                        if (!temp)
                                goto out;

                        download->url = (char**)temp;

                        temp = realloc(download->filename, url_cap * sizeof *download->filename);
                        if (!temp)
                                goto out;

                        download->filename = (char**)temp;

                        temp = realloc(download->filepath, url_cap * sizeof *download->filepath);
                        if (!temp)
                                goto out;

                        download->filepath = (char**)temp;
                }

                download->url[download->download_count] = strdup(ctx->input_buf);
                if (!download->url[download->download_count])
                        goto out;

                download->filename[download->download_count] = strdup(base_path(download->url[download->download_count]));
                download->filepath[download->download_count] = download->filename[download->download_count];

                download->download_count++;
        }

        retval = DM_OK;
out:
        return retval;
}

int dm_size_unit(double *size, const char **unit)
{
        int retval = DM_OK;

        if (!size || !unit) {
                retval = -DM_FAIL;
                goto out;
        }

        /* 
         * Note: Do not change the order of these
         * statements as the conversion logic has
         * been encoded within their placement order.
         */
        if (*size >= BYTES_PER_GIB) {
                *size /= BYTES_PER_GIB;
                *unit = size_unit[GB_UNIT_IDX];
                goto out;
        }

        if (*size >= BYTES_PER_MIB) {
                *size /= BYTES_PER_MIB;
                *unit = size_unit[MB_UNIT_IDX];
                goto out;
        }

        if (*size >= BYTES_PER_KIB) {
                *size /= BYTES_PER_KIB;
                *unit = size_unit[KB_UNIT_IDX];
                goto out;
        }

        /* base case */
        *unit = size_unit[BYTES_UNIT_IDX];

out:
        return retval;
}

int dm_speed_unit(double *speed, const char **unit)
{
        int retval = DM_OK;

        if (!speed || !unit) {
                retval = -DM_FAIL;
                goto out;
        }

        /* 
         * Note: Do not change the order of these
         * statements as the conversion logic has
         * been encoded within their placement order.
         */
        if (*speed >= BYTES_PER_GIB) {
                *speed /= BYTES_PER_GIB;
                *unit = speed_unit[GB_UNIT_IDX];
                goto out;
        }

        if (*speed >= BYTES_PER_MIB) {
                *speed /= BYTES_PER_MIB;
                *unit = speed_unit[MB_UNIT_IDX];
                goto out;
        }

        if (*speed >= BYTES_PER_KIB) {
                *speed /= BYTES_PER_KIB;
                *unit = speed_unit[KB_UNIT_IDX];
                goto out;
        }

        /* base case */
        *unit = speed_unit[BYTES_UNIT_IDX];

out:
        return retval;
}

int dm_speed_unit_bits(double *speed_bits, const char **unit)
{
        int retval = DM_OK;

        if (!speed_bits || !unit) {
                retval = -DM_FAIL;
                goto out;
        }

        /* 
         * Note: Do not change the order of these
         * statements as the conversion logic has
         * been encoded within their placement order.
         */
        if (*speed_bits >= BITS_PER_GIGABIT) {
                *speed_bits /= BITS_PER_GIGABIT;
                *unit = speed_unit_bits[GBPS_UNIT_IDX];
                goto out;
        }

        if (*speed_bits >= BITS_PER_MEGABIT) {
                *speed_bits /= BITS_PER_MEGABIT;
                *unit = speed_unit_bits[MBPS_UNIT_IDX];
                goto out;
        }

        if (*speed_bits >= BITS_PER_KILOBIT) {
                *speed_bits /= BITS_PER_KILOBIT;
                *unit = speed_unit_bits[KBPS_UNIT_IDX];
                goto out;
        }

        /* base case */
        *unit = speed_unit_bits[BITS_UNIT_IDX];

out:
        return retval;
}

void dm_format_time(char *buf, size_t buf_size, unsigned long seconds)
{
        /* 
         * Fallback for unknown, infinite, or 
         * excessively long ETAs (more than 24 hours).
         */
        if (seconds == 0 || seconds > SECONDS_PER_DAY) {
                snprintf(buf, buf_size, "--:--");
                return;
        }

        unsigned long hours = seconds / SECONDS_PER_HOUR;
        unsigned long minutes = (seconds % SECONDS_PER_HOUR) / MINUTES_PER_HOUR;
        seconds = seconds % SECONDS_PER_MINUTE;

        if (hours > 0) {
                snprintf(buf, buf_size, "%02d:%02d:%02d",
                                (int)hours,
                                (int)minutes,
                                (int)seconds);
        } else
                snprintf(buf, buf_size, "%02d:%02d", (int)minutes, (int)seconds);
}

void dm_format_progress(char *buf, size_t buf_size, size_t progress_len)
{
        if (!buf || buf_size == 0)
                return;

        if (progress_len >= buf_size)
                progress_len = buf_size - 1;

        for (size_t i = 0; i < buf_size; i++)
                buf[i] = i < progress_len
                        ? PROGRESS_FULL_CHAR
                        : PROGRESS_EMPTY_CHAR;

        buf[progress_len] = PROGRESS_ARROW_CHAR;
}

void dm_log_version(void)
{
        LOG_VA("Version %d.%d", VERSION_MAJOR, VERSION_MINOR);
}

void dm_log_usage(void)
{
        LOG_VA("Usage: %s [options] [URI]...", exec_name);
        LOG_VA("For more info use '%s -h'", exec_name);
}

void dm_log_help(void)
{
        LOG_VA("Usage: %s [options] [URI]...", exec_name);
        LOG("Options:");
        LOG("\t-v: display version number.");
        LOG("\t-h: display this help message.");
        LOG("\t-d <path>: specify a directory (does not create the directory!).");
        LOG("\t-i <input file>: input specify a file containing URI.");
        putc('\n', stdout);
        LOG("\t--sync: use synchronous downloads (asynchronous by default).");
        LOG("\t--silent: disable download progress (enabled by default).");
}

void dm_log_position_row(size_t row)
{
        printf("\033[u\r");

        if (row > 0)
                printf("\033[%zuB", row);

        printf(ASCII_CLEAR_LINE);
}

void dm_log_download(struct dm_download *download)
{
        struct dm_transfer *transfer;
        const struct dm_transfer_stats *stats;
        const char *filename;

        double dlnow_conv, dltotal_conv;
        double dlspeed_conv, dlspeed_bits_conv;

        const char *dlnow_unit, *dltotal_unit;
        const char *dlspeed_unit, *dlspeed_bits_unit;

        curl_off_t dlremaining;
        unsigned long eta_seconds;

        double progress;
        int percent, idx_width;
        size_t progress_len, row, filename_len, printable_len;

        if (!download || !download->transfer)
                return;

        idx_width = snprintf(NULL, 0, "%zu", download->download_count);

        for (size_t i = 0; i < download->transfer_count; i++) {
                transfer = &download->transfer[i];

                if (!transfer->update_log && transfer->log_rendered)
                        continue;

                stats = &transfer->stats;
                filename = download->filename[transfer->idx];

                printable_len = filename_len > MAX_FILENAME_LEN
                        ? MAX_FILENAME_LEN - 3
                        : filename_len;

                dlnow_conv = (double)stats->dlnow;
                dlspeed_conv = (double)stats->dlspeed;
                dlspeed_bits_conv = (double)stats->dlspeed * BITS_PER_BYTE;

                if (dm_size_unit(&dlnow_conv, &dlnow_unit) != DM_OK)
                        continue;

                if (dm_speed_unit(&dlspeed_conv, &dlspeed_unit) != DM_OK)
                        continue;

                if (dm_speed_unit_bits(&dlspeed_bits_conv,
                                        &dlspeed_bits_unit) != DM_OK)
                        continue;

                /*
                 * Synchronous downloads share one row.
                 * Asynchronous downloads receive one row per transfer.
                 */
                row = download->mode == DOWNLOAD_SYNC
                        ? 0
                        : transfer->idx;

                if (stats->dltotal <= 0) {
                        if (!download->log_anchor_saved) {
                                printf("\033[s");
                                download->log_anchor_saved = true;
                        }

                        dm_log_position_row(row);

                        printf("[%*zu/%-*zu] %-*.*s "
                               "[%3.3g %s / unknown] "
                               "%.3g %s (%.3g %s)",
                               idx_width, transfer->idx + 1,
                               idx_width, download->download_count,
                               MAX_FILENAME_LEN, (int)printable_len, filename,
                               dlnow_conv, dlnow_unit,
                               dlspeed_conv, dlspeed_unit,
                               dlspeed_bits_conv, dlspeed_bits_unit);

                        transfer->log_rendered = true;
                        transfer->update_log = false;
                        continue;
                }

                dltotal_conv = (double)stats->dltotal;

                if (dm_size_unit(&dltotal_conv, &dltotal_unit) != DM_OK)
                        continue;

                progress = (double)stats->dlnow / (double)stats->dltotal;

                if (progress < 0.0)
                        progress = 0.0;
                else if (progress > 1.0)
                        progress = 1.0;

                percent = (int)round(progress * 100.0);
                progress_len = (size_t)round(progress * PROGRESS_BUF_SIZE);

                if (progress_len >= PROGRESS_BUF_SIZE)
                        progress_len = PROGRESS_BUF_SIZE - 1;

                dlremaining = 0;
                eta_seconds = 0;

                if (stats->dlnow <= stats->dltotal) {
                        dlremaining = stats->dltotal - stats->dlnow;

                        if (stats->dlspeed > 0)
                                eta_seconds = (unsigned long)(dlremaining / stats->dlspeed
                                                + (dlremaining % stats->dlspeed != 0));
                }

                dm_format_time(transfer->time_buf, TIME_BUF_SIZE, eta_seconds);
                dm_format_progress(transfer->progress_buf, PROGRESS_BUF_SIZE, progress_len);

                if (!download->log_anchor_saved) {
                        printf("\033[s");
                        download->log_anchor_saved = true;
                }

                dm_log_position_row(row);

                printf("[%*zu/%-*zu] %-*.*s "
                       "%3d%% [%s] "
                       "[%3.3g %s / %3.3g %s] "
                       "%.3g %s (%.3g %s) %s ETA",
                       idx_width, transfer->idx + 1,
                       idx_width, download->download_count,
                       MAX_FILENAME_LEN, (int)printable_len, filename,
                       percent,
                       transfer->progress_buf,
                       dlnow_conv, dlnow_unit,
                       dltotal_conv, dltotal_unit,
                       dlspeed_conv, dlspeed_unit,
                       dlspeed_bits_conv, dlspeed_bits_unit,
                       transfer->time_buf);

                transfer->log_rendered = true;
                transfer->update_log = false;
        }

        fflush(stdout);
}
