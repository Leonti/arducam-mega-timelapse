# The Arduino core only uses LittleFS if there's a component with this name. The real one comes
# from idf_component.yml.
idf_component_register(REQUIRES joltwallet__littlefs)
