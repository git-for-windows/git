#!/bin/sh

test_description='racy GIT'

. ./test-lib.sh

# This test can give false success if your machine is sufficiently
# slow or your trial happened to happen on second boundary.

for trial in 0 1 2 3 4
do
	test_expect_success "Racy git trial #$trial part A" '
		rm -f .git/index &&
		echo frotz >infocom &&
		git update-index --add infocom &&
		echo xyzzy >infocom &&

		git diff-files -p >out &&
		test_file_not_empty out
	'
	sleep 1

	test_expect_success "Racy git trial #$trial part B" '
		echo xyzzy >cornerstone &&
		git update-index --add cornerstone &&

		git diff-files -p >out &&
		test_file_not_empty out
	'
done

test_expect_success 'notice a rewrite that keeps size and mtime' '
	test_config core.useChangeTime true &&
	echo frotz >rewritten &&
	test-tool chmtime =1700000000 rewritten &&
	git update-index --add rewritten &&

	# ctime may only be compared to the second
	sleep 1 &&
	echo xyzzy >rewritten &&
	test-tool chmtime =1700000000 rewritten &&
	echo "AM rewritten" >expect &&
	GIT_TEST_FSCACHE=false git status --porcelain rewritten >actual &&
	test_cmp expect actual &&
	GIT_TEST_FSCACHE=true git status --porcelain rewritten >actual &&
	test_cmp expect actual
'

test_expect_success MINGW 'the FSCache and lstat() agree on ctime' '
	git init agree &&
	(
		cd agree &&
		git config core.useChangeTime true &&
		echo frotz >changed &&
		echo frotz >written &&
		git add changed written &&

		# ctime may only be compared to the second
		sleep 1 &&
		# the ChangeTime of "changed" becomes its latest time, while
		# that of "written" stays equal to its LastWriteTime
		test-tool chmtime =1700000000 changed &&
		echo frotz >written &&
		GIT_TEST_FSCACHE=true git update-index --refresh &&
		GIT_TEST_FSCACHE=false git diff-files >actual &&
		test_must_be_empty actual
	)
'

test_done
