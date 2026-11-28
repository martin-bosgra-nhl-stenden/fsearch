int main(void) {
    const char *paths[] = {"/tmp/space and #%+?.txt", "/tmp/é日本語.txt", "/tmp/new\nline", "/tmp/nonutf8-\xff"};
    GString *uris=g_string_new(NULL),*copied=g_string_new("copy"),*text=g_string_new(NULL);
    GError *error=NULL;
    for (size_t i=0;i<sizeof(paths)/sizeof(paths[0]);i++) {
        g_assert(append_path(uris,copied,NULL,paths[i],&error)); g_assert(!error);
        g_assert(append_path(NULL,NULL,text,paths[i],&error)); g_assert(!error);
    }
    char **decoded=g_uri_list_extract_uris(uris->str); g_assert(g_strv_length(decoded)==4);
    for(size_t i=0;i<4;i++){char *path=g_filename_from_uri(decoded[i],NULL,&error);g_assert(!error);g_assert(path && !strcmp(path,paths[i]));g_free(path);}
    g_assert(g_utf8_validate(text->str,text->len,NULL));
    g_assert(strstr(uris->str,"%0A")); g_assert(strstr(uris->str,"%FF"));
    g_assert(!strncmp(copied->str,"copy\nfile:",10));
    g_strfreev(decoded);g_string_free(uris,TRUE);g_string_free(copied,TRUE);g_string_free(text,TRUE);
    puts("PASS: URI round trip for Unicode, spaces, reserved characters, embedded newline and non-UTF-8 filename");
    uris=g_string_new(NULL);copied=g_string_new("copy");text=g_string_new(NULL);
    enum { COUNT=1000000 }; char path[128];
    for(unsigned i=0;i<COUNT;i++){snprintf(path,sizeof path,"/tmp/FSearch tests/file-%07u.txt",i);g_assert(append_path(uris,copied,NULL,path,&error));g_assert(append_path(NULL,NULL,text,path,&error));}
    size_t u=0,c=0,t=0;for(size_t i=0;i<uris->len;i++)u+=uris->str[i]=='\n';for(size_t i=0;i<copied->len;i++)c+=copied->str[i]=='\n';for(size_t i=0;i<text->len;i++)t+=text->str[i]=='\n';
    g_assert(u==COUNT && c==COUNT && t==COUNT-1);g_assert(strstr(uris->str,"file-0999999.txt\r\n"));g_assert(strstr(text->str,"file-0999999.txt"));
    printf("PASS: %d paths encoded in all three formats (%zu bytes)\n",COUNT,uris->len+copied->len+text->len);
    g_string_free(uris,TRUE);g_string_free(copied,TRUE);g_string_free(text,TRUE);return 0;
}
