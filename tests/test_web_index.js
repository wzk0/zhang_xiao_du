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
  const data = Buffer.from(await blob.arrayBuffer());
  fs.writeFileSync(process.argv[2],data);
  // A CRC failure must be a cache miss, even with readable compressed text.
  for(let i=data.readUInt32LE(28);i<data.length;i+=12+data.readUInt32LE(i+4)) data[i+8]^=1;
  fs.writeFileSync(process.argv[3],data);
  const symbols = '😀😁😂😃😄😅😆😇😈😉😀';
  const preview = await packBook({bytes:new TextEncoder().encode(symbols),chars:11},()=>{});
  assert.equal(preview.index.missing.length,10);
  const epub = new TextEncoder().encode('正文😀\n中段文本\n\n结尾内容');
  const toc = [{offset:0,title:'开头'}, {offset:11,title:'中段'}, {offset:25,title:'结尾'}];
  const book = await packBook({bytes:epub,chars:11,toc},()=>{});
  fs.writeFileSync(process.argv[4],Buffer.from(await book.blob.arrayBuffer()));
  console.log('web_index:',bytes.length,'bytes, index',index.trailer.size,'bytes');
})().catch(e=>{console.error(e); process.exitCode=1;});
