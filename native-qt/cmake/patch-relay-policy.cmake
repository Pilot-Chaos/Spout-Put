# The pinned libdatachannel Relay policy only filters advertised candidates.
# Enforce it when libjuice builds pairs as well, so an ICE-lite WHIP server's
# host candidate remains usable THROUGH TURN without allowing a direct pair.
# Local MPL-2.0 modification; all source changes are reproduced below.
function(game_capture_patch_relay_source path original patched before1 after1 before2 after2)
    file(READ "${path}" source)
    string(REPLACE "\r\n" "\n" source "${source}")
    string(SHA256 digest "${source}")
    if(digest STREQUAL patched)
        return()
    endif()
    # A tree patched before the product rename still carries the older comment label inside the
    # same code (only the text differs), so an existing build directory must be recognised as done
    # instead of being reported as a changed dependency.
    if(NOT "${ARGV7}" STREQUAL "" AND digest STREQUAL "${ARGV7}")
        return()
    endif()
    if(NOT digest STREQUAL original)
        message(FATAL_ERROR "Relay-only patch source changed: ${path}; review the pinned dependency")
    endif()
    # The literals below are bracket arguments, so they carry the line endings of THIS file. A
    # checkout with CRLF (git autocrlf, no .gitattributes pin) therefore produced patterns with \r\n
    # that never matched the LF-normalised source above: the replacement silently did nothing, the
    # patched hash never matched, and a fresh configure aborted with "did not produce expected
    # source". Normalise the patterns here so the patch applies the same way from either checkout.
    string(REPLACE "\r\n" "\n" before1 "${before1}")
    string(REPLACE "\r\n" "\n" after1 "${after1}")
    string(REPLACE "\r\n" "\n" before2 "${before2}")
    string(REPLACE "\r\n" "\n" after2 "${after2}")
    string(REPLACE "${before1}" "${after1}" source "${source}")
    if(NOT before2 STREQUAL "")
        string(REPLACE "${before2}" "${after2}" source "${source}")
    endif()
    string(SHA256 digest "${source}")
    if(NOT digest STREQUAL patched)
        message(FATAL_ERROR "Relay-only patch did not produce expected source: ${path}")
    endif()
    file(WRITE "${path}" "${source}")
endfunction()

function(game_capture_patch_relay_policy source_dir)
    game_capture_patch_relay_source("${source_dir}/deps/libjuice/include/juice/juice.h"
                # The patched digest is the SHA-256 of the literals below applied to the ORIGINAL-normalised
        # source, not a hand-written value: the previous digest here did not match the literals, so
        # the patch aborted on every tree that had not already been patched.
        "eb53b351bd3ae21ce9046daab3cd2e66b8b7bd7d329ed0c2a338c1b3d0dc2e2a" "edc144d90523098d5fd0704ce806cc26b4bae766e0e8e42ab90c639637a59848"
        [=[	void *user_ptr;

} juice_config_t;]=] [=[	void *user_ptr;

	// Spout Put: enforce relay policy on candidate pairs, not just signaling.
	int relay_only;

} juice_config_t;]=]
        "" "" "6622f806120b85e1468de219f1e75ae4e5fde25212db018f6eaac7ed9f2b82c7"
    )
    game_capture_patch_relay_source("${source_dir}/deps/libjuice/src/agent.c"
        "176ef9c3256ebc4e8f46068cb0f7e64e41f841129219db7689342a9c2e03fd6e" "ad522874140c6652b6b364df61510ebf52efa1e30dfd93db6693fab8b96647a4"
        [=[	agent->config.concurrency_mode = config->concurrency_mode;]=] [=[	agent->config.concurrency_mode = config->concurrency_mode;
	agent->config.relay_only = config->relay_only;]=]
        [=[ice_candidate_t *remote) {
	ice_candidate_pair_t pair;]=] [=[ice_candidate_t *remote) {
	// A host/reflexive pair must never bypass an explicit relay-only policy.
	if (agent->config.relay_only && (!local || local->type != ICE_CANDIDATE_TYPE_RELAYED))
		return 0;
	ice_candidate_pair_t pair;]=]
    )
    game_capture_patch_relay_source("${source_dir}/src/impl/icetransport.cpp"
        "effc78d46f79768712d2705d81d397ad97155a684ffec2657af01bcb075496cd" "0ffab573e21b1bf099c87428d81b2f2c58d3565a315cc9f0a96653451ed0f567"
        [=[	juice_config_t jconfig = {};]=] [=[	juice_config_t jconfig = {};
	jconfig.relay_only = config.iceTransportPolicy == TransportPolicy::Relay;]=]
        "" ""
    )
endfunction()
