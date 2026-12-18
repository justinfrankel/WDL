/^"/ {
  libraries[++nlibs] = $0
  first[nlibs] = n + 1
  next
}
NF && $1 !~ /^#/ {
  for (i = 1; i <= NF; ++i) {
    names[++n] = $i
    symbols[n] = $i
    sub(/^\?/, "", names[n])
  }
}
END {
  print "#ifdef SWELL_DEFINE_IMPORTS"
  print "#include \"swell-dynload.h\""
  print "void *swell_" group "_imports[" n "];"
  print "bool swell_load_" group "()"
  print "{"
  print "  static const char *const libraries[] = {"
  for (i = 1; i <= nlibs; ++i) print "    " libraries[i] ","
  print "  };"
  print "  static const char *const symbols[] = {"
  first[nlibs + 1] = n + 1
  for (j = 1; j <= nlibs; ++j) {
    for (i = first[j]; i < first[j + 1]; ++i) print "    \"" symbols[i] "\","
    print "    NULL,"
  }
  print "  };"
  print "  static const bool loaded = load_libraries(\"" group "\", libraries, symbols, swell_" group "_imports);"
  print "  return loaded;"
  print "}"
  print "#else"
  print "extern void *swell_" group "_imports[];"
  print "bool swell_load_" group "();"
  print "#endif"
  for (i = 1; i <= n; ++i) {
    print "#undef " names[i]
    print "#define " names[i] " (*(__typeof__(&" names[i] "))swell_" group "_imports[" i-1 "])"
  }
}
