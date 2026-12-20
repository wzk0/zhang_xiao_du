// Generate only the index. The Python tool keeps the canonical UTF-8 bytes
// and zlib compression, including the original byte offsets of all bookmarks.
const fs = require('node:fs');
const vm = require('node:vm');
const html = fs.readFileSync(__dirname + '/../assets/web/transfer.html', 'utf8');
const codec = html.split('<script id="codec">')[1].split('</script>')[0];
vm.runInThisContext(codec);
(async () => {
  const raw = fs.readFileSync(0);
  const {trailer} = await preindex(raw, Number(process.argv[2]), [], () => {});
  process.stdout.write(Buffer.from(await trailer.arrayBuffer()));
})().catch(error => { console.error(error); process.exitCode = 1; });
