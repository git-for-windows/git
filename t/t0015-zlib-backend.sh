#!/bin/sh

test_description='zlib backend selection'

. ./test-lib.sh

sane_unset GIT_TEST_ZLIB_BACKEND

test_lazy_prereq SIROCCO '
	test sirocco = "$(GIT_TEST_ZLIB_BACKEND=sirocco test-tool zlib backend)"
'

test_expect_success 'native zlib is the default with or without a repository' '
	test-tool zlib backend >actual &&
	nongit test-tool zlib backend >outside &&
	echo zlib >expect &&
	test_cmp expect actual &&
	test_cmp expect outside
'

test_expect_success 'empty test backend uses configuration or the default' '
	GIT_TEST_ZLIB_BACKEND= test-tool zlib backend >actual &&
	echo zlib >expect &&
	test_cmp expect actual &&
	test_config core.zlibBackend invalid &&
	test_must_fail env GIT_TEST_ZLIB_BACKEND= \
		test-tool zlib backend 2>err &&
	test_grep "unavailable or invalid zlib backend: .invalid." err
'

test_expect_success 'reject an empty configured backend' '
	test_config core.zlibBackend "" &&
	test_must_fail test-tool zlib backend 2>err &&
	test_grep "unavailable or invalid zlib backend: ..$" err
'

test_expect_success 'test backend overrides repository config and -c' '
	test_config core.zlibBackend zlib &&
	test_must_fail env GIT_TEST_ZLIB_BACKEND=invalid \
		test-tool zlib backend 2>err &&
	test_grep "unavailable or invalid zlib backend: .invalid." err &&
	test_config core.zlibBackend invalid &&
	GIT_TEST_ZLIB_BACKEND=zlib test-tool zlib backend >actual &&
	echo zlib >expect &&
	test_cmp expect actual &&
	GIT_TEST_ZLIB_BACKEND=zlib git -c core.zlibBackend=invalid \
		hash-object -w --stdin </dev/null >actual
'

test_expect_success 'command-line config overrides an unavailable backend' '
	test_config core.zlibBackend invalid &&
	GIT_CONFIG_PARAMETERS="${SQ}core.zlibBackend=zlib${SQ}" \
		test-tool zlib backend >actual &&
	echo zlib >expect &&
	test_cmp expect actual
'

test_expect_success 'reject an unknown backend' '
	test_config core.zlibBackend invalid &&
	test_must_fail test-tool zlib backend 2>err &&
	test_grep "unavailable or invalid zlib backend: .invalid." err &&
	mkdir -p subdir &&
	(
		cd subdir &&
		test_must_fail test-tool zlib backend 2>../nested.err
	) &&
	test_grep "unavailable or invalid zlib backend: .invalid." nested.err &&
	nongit test_must_fail env GIT_DIR="$TRASH_DIRECTORY/.git" \
		test-tool zlib backend 2>explicit.err &&
	test_grep "unavailable or invalid zlib backend: .invalid." explicit.err
'

test_expect_success !SIROCCO 'reject sirocco when not built in' '
	test_config core.zlibBackend sirocco &&
	test_must_fail test-tool zlib backend 2>err &&
	test_grep "unavailable or invalid zlib backend: .sirocco." err
'

test_expect_success SIROCCO 'select sirocco unless the test backend overrides it' '
	test_config core.zlibBackend sirocco &&
	test-tool zlib backend >actual &&
	echo sirocco >expect &&
	test_cmp expect actual &&
	GIT_TEST_ZLIB_BACKEND=zlib test-tool zlib backend >actual &&
	echo zlib >expect &&
	test_cmp expect actual
'

test_done
