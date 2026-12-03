#include <ogi/c_string_build.hpp>
#include <ogi/io/byte_sink.hpp>
#include <ogi/io/file_path.hpp>
#include <ogi/io/owned_temporary_directory.hpp>
#include <ogi/io/prepared_output.hpp>
#include <ogi/io/read_fd.hpp>
#include <ogi/io/write_fd.hpp>
#include <ogi/magic/cstddef.hpp>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>

namespace {
#define CHECK(expression) do { if(!(expression)) { \
  fprintf(stderr,"file path:%d %s\n",__LINE__,#expression); abort(); \
} } while(false)

using namespace ogi::io;
using ogi::magic::memcmp;
constexpr ogi::uint8_t payload[]{1,0,254,5};
constexpr ogi::uint8_t changed[]{1,0,253,5};

struct fixture {
  char directory_name[64]{"/tmp/ogi-io-file-path-XXXXXX"};
  owned_temporary_directory directory;
  char first[128]{},second[128]{},third[128]{},temporary[128]{};

  explicit fixture() {
    CHECK(directory.create(directory_name)==0);
    path(first,"first");
    path(second,"second");
    path(third,"third");
    path(temporary,"temporary.XXXXXX");
  }
  ~fixture(){
    CHECK(remove_child(directory.descriptor(),"first")==0);
    CHECK(remove_child(directory.descriptor(),"second")==0);
    CHECK(remove_child(directory.descriptor(),"third")==0);
    CHECK(directory.finish()==0&&directory.directory_cleaned());
  }
  void path(char (&value)[128],const char* name) {
    const ogi::string_view parts[]{directory_name,"/",name};
    CHECK(ogi::try_build_c_string(value,sizeof(value),parts,3));
  }
};

void write_file(const char* path,ogi::span<const ogi::uint8_t> bytes) {
  ogi::uint8_t scratch[3]{};
  owned_buffered_fd_sink sink;
  CHECK(sink.open_exclusive(path)==0);
  CHECK(sink.bind_buffer({scratch,sizeof(scratch)})==0);
  CHECK(sink.raw(bytes)==0);
  CHECK(sink.finish()==0);
}

void file_helpers(){
  fixture files;
  CHECK(create_directory_exclusive(files.directory_name)==EEXIST);
  CHECK(remove_child(files.directory.descriptor(),"../escape")==EINVAL);
  CHECK(remove_child(files.directory.descriptor(),".")==EINVAL);
  CHECK(remove_child(files.directory.descriptor(),"..")==EINVAL);
  char too_short[]{'a','b'};
  CHECK(canonical_path(files.directory_name,{too_short,sizeof(too_short)})==ENAMETOOLONG);
  CHECK(too_short[0]=='a'&&too_short[1]=='b');
  char canonical[128]{};
  CHECK(canonical_path(files.directory_name,{canonical,sizeof(canonical)})==0);
  CHECK(canonical[0]=='/');

  write_file(files.first,{payload,sizeof(payload)});
  write_file(files.second,{changed,sizeof(changed)});
  readonly_file_status info{};
  CHECK(inspect_path(files.first,info)==0&&info.regular&&info.bytes==sizeof(payload));
  CHECK(inspect_path(files.directory_name,info)==0&&!info.regular);
  ogi::uint8_t left[2]{},right[3]{};
  bool identical=true;
  CHECK(compare_regular_files(files.first,files.first,{left,2},{left,2},4,identical)==EINVAL&&identical);
  CHECK(compare_regular_files(files.first,files.first,{left,2},{right,3},3,identical)==EFBIG&&identical);
  CHECK(compare_regular_files(files.first,files.second,{left,2},{right,3},4,identical)==0&&!identical);

  ogi::uint8_t copy_buffer[2]{};
  {
    prepared_output wrong_extent;
    CHECK(wrong_extent.copy_temporary_from_path(files.third,files.temporary,files.first,3,
      {copy_buffer,sizeof(copy_buffer)},0600)==EIO);
    CHECK(wrong_extent.temporary_cleaned());
    CHECK(inspect_path(files.third,info)==ENOENT);
  }
  files.path(files.temporary,"temporary.XXXXXX");
  {
    prepared_output copy;
    CHECK(copy.copy_temporary_from_path(files.third,files.temporary,files.first,4,
      {copy_buffer,sizeof(copy_buffer)},0600)==0);
    CHECK(copy.publish_no_replace()==0&&copy.temporary_cleaned());
    CHECK(compare_regular_files(files.first,files.third,{left,2},{right,3},4,identical)==0&&identical);
  }
  owned_readonly_file original,duplicate;
  CHECK(original.open_readonly(files.first)==0);
  CHECK(duplicate.adopt_duplicate(original.descriptor())==0);
  CHECK(duplicate.descriptor()!=original.descriptor());
  const auto duplicate_flags=fcntl(duplicate.descriptor(),F_GETFD);
  CHECK(duplicate_flags>=0&&(duplicate_flags&FD_CLOEXEC));
  CHECK(duplicate.finish()==0);
  const auto status=read_fd_some(original.descriptor(),{left,2});
  CHECK(!status.error_number&&status.bytes_read==sizeof(left)&&!memcmp(left,payload,sizeof(left)));
}

void spool_and_sink(){
  owned_readonly_file spool;
  CHECK(spool.open_anonymous_spool()==0);
  const auto spool_flags=fcntl(spool.descriptor(),F_GETFD);
  CHECK(spool_flags>=0&&(spool_flags&FD_CLOEXEC));
  struct stat information{};
  CHECK(fstat(spool.descriptor(),&information)==0&&information.st_nlink==0);
  const auto borrowed=descriptor_sink(spool.descriptor());
  CHECK(borrowed&&borrowed.write("ab")&&borrowed.write({"\0z",2})&&borrowed.flush());
  CHECK(!descriptor_sink(-1).write("invalid"));
  CHECK(!is_terminal(spool.descriptor()));
  CHECK(spool.map_readonly(4)==0);
  spool.advise_sequential();
  CHECK(spool.view().size()==4&&!memcmp(spool.view().data,"ab\0z",4));
  CHECK(spool.finish()==0);
}
} // namespace

int main(){
  file_helpers();
  spool_and_sink();
}
