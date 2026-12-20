// Run the actual offline scripts without a browser or npm dependencies.
const fs = require('node:fs');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const html = fs.readFileSync('assets/web/transfer.html', 'utf8');
for (const id of ['pako','codec']) {
  const code = html.split('<script id="'+id+'">')[1].split('</script>')[0];
  vm.runInThisContext(code);
}

(async () => {
  const text = '第一章\n😀\n' + '字\u00a0W。好！\tXYZ\n'.repeat(2100)
    + 'Chapter 2\n' + '书'.repeat(170000) + '\n' + '\n'.repeat(260000) + '第三章\n'.repeat(65535) + '第四章 ' + '长'.repeat(30) + '\n';
  const bytes = new TextEncoder().encode(text);
  const chars = Array.from(text.replace(/\s/g,'')).length;
  const {blob,index} = await packBook({bytes,chars},()=>{});
  assert.equal(index.pages.length,7);
  assert.equal(index.chapters,65538);
  const directory = Buffer.from(await index.directory.arrayBuffer());
  const titles = 8 + 8 * index.chapters;
  assert.equal(directory.toString('utf8',titles,directory.readUInt32LE(12)),'第一章');
  assert.equal(directory.readUInt32LE(titles-4),directory.length);
  const gbk = await prepareBook({buffer:Uint8Array.of(0xc4,0xe3,0xba,0xc3).buffer},()=>{});
  assert.equal(gbk.preview,'你好');
  assert.equal(gbk.format,'GBK');
  const data = Buffer.from(await blob.arrayBuffer());
  fs.writeFileSync(process.argv[2],data);
  // A CRC failure must be a cache miss, even with readable compressed text.
  for(let i=data.readUInt32LE(28);i<data.length;i+=12+data.readUInt32LE(i+4)) data[i+8]^=1;
  fs.writeFileSync(process.argv[3],data);
  const symbols = '😀😁😂😃😄😅😆😇😈😉😀';
  const preview = await packBook({bytes:new TextEncoder().encode(symbols),chars:11},()=>{});
  assert.equal(preview.index.missing.length,10);
  const epub = new TextEncoder().encode('正文😀\n中段文本\n\n结尾内容');
  // Native links to image-only dividers share the following text offset.
  // The resulting compressed book is also read by test_reader_preindex.c.
  const epubToc=epubDirectory();
  epubToc.append(0,23,'开头',[{offset:11,title:'中段',native:true}]);
  epubToc.append(25,0,'结尾',[]);
  epubToc.append(25,0,'',[]);
  epubToc.append(25,12,'',[{offset:0,title:'结尾',native:false}]);
  const {toc}=epubToc;
  assert.deepEqual(toc,[{offset:0,title:'开头'}, {offset:11,title:'中段'}, {offset:25,title:'结尾'}]);

  const split=epubDirectory();
  split.append(0,12,'版权信息',[]);
  split.append(14,0,'1',[]);
  split.append(14,12,'',[]);
  split.append(28,0,'',[{offset:0,title:'2',native:true}]);
  split.append(28,12,'',[{offset:0,title:'2',native:false}]);
  split.append(42,12,'',[{offset:0,title:'3',native:false}]);
  split.append(56,0,'插图',[]);
  split.append(56,12,'4',[]);
  split.append(70,0,'封底',[]);
  assert.deepEqual(split.toc.map(t=>[t.offset,t.title]),
    [[0,'版权信息'],[14,'1'],[28,'2'],[42,'3'],[56,'4']]);
  const book = await packBook({bytes:epub,chars:11,toc},()=>{});
  fs.writeFileSync(process.argv[4],Buffer.from(await book.blob.arrayBuffer()));
  console.log('web_index:',bytes.length,'bytes, index',index.trailer.size,'bytes');
})().catch(e=>{console.error(e); process.exitCode=1;});
