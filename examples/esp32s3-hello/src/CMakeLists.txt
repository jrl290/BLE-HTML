# page.html.gz is page/index.html packed by tools/pack.py (pack_page.py does it before each PlatformIO
# build; with idf.py, run tools/pack.py yourself). It is linked in as _binary_page_html_gz_start/_end.
idf_component_register(SRCS "main.c"
                       EMBED_FILES "page.html.gz"
                       PRIV_REQUIRES blehtml esp_driver_gpio esp_timer)
