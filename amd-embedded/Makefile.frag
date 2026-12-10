$(builddir)/psampler.lo: $(PSAMPLER_AMD_ARCHIVE)

$(PSAMPLER_AMD_ARCHIVE): $(srcdir)/amd-embedded/build.py $(srcdir)/amd-embedded/loaders.patch $(srcdir)/amd-embedded/psampler_amd_assets.hpp $(PSAMPLER_AMD_PACKAGE_ROOT)/SHA256SUMS
	"$(PSAMPLER_AMD_PYTHON)" "$(srcdir)/amd-embedded/build.py" \
		"$(PSAMPLER_AMD_PACKAGE_ROOT)" "$@" --cc "$(CC)" --cxx "$(CXX)" --ar "$(AR)"
