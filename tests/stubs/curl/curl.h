/* Only what app/influx.c uses of curl. The functions are in tests/test_outputs.c. */
#ifndef STUB_CURL_H
#define STUB_CURL_H

typedef struct StubCurl CURL;
typedef enum { CURLE_OK } CURLcode;
struct curl_slist;

typedef enum {
    CURLOPT_USERNAME,
    CURLOPT_PASSWORD,
    CURLOPT_URL,
    CURLOPT_POST,
    CURLOPT_POSTFIELDS,
    CURLOPT_POSTFIELDSIZE,
    CURLOPT_HTTPHEADER,
    CURLOPT_WRITEFUNCTION,
    CURLOPT_TIMEOUT,
    CURLOPT_NOSIGNAL,
    CURLOPT_FOLLOWLOCATION,
    CURLOPT_CAPATH,
    CURLOPT_SSL_VERIFYPEER,
    CURLOPT_SSL_VERIFYHOST
} CURLoption;
typedef enum { CURLINFO_RESPONSE_CODE } CURLINFO;

CURL *curl_easy_init(void);
CURLcode curl_easy_setopt(CURL *handle, CURLoption option, ...);
CURLcode curl_easy_perform(CURL *handle);
CURLcode curl_easy_getinfo(CURL *handle, CURLINFO info, ...);
void curl_easy_cleanup(CURL *handle);
const char *curl_easy_strerror(CURLcode code);
char *curl_easy_escape(CURL *handle, const char *text, int length);
void curl_free(void *memory);
struct curl_slist *curl_slist_append(struct curl_slist *list, const char *text);
void curl_slist_free_all(struct curl_slist *list);

#endif
