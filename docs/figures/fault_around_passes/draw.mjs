// Regenerate with node docs/figures/fault_around_passes/draw.mjs. No packages needed.
// Illustrative excerpts from Small pass 0 (4 KiB, 16 pages, seed 42).
// Keep only the displayed samples, not a second implementation of the schedulers.
// For randomized examples check the full page-list fingerprint or mask against
// the first native_scan / cache_scan before transcribing the endpoints.
import {readdirSync, readFileSync, writeFileSync} from 'node:fs';
import assert from 'node:assert/strict';

const here = import.meta.url;
const root = new URL('../../../testcases/do_fault_around/', here);
const pending = new Set(readdirSync(root, {withFileTypes:true})
    .filter(entry => entry.isDirectory())
    .flatMap(({name}) => readdirSync(new URL(name+'/',root))
        .filter(file => file.endsWith('.yaml')).map(file => name+'/'+file.slice(0,-5))));
const ink = '#233f53', blue = '#156786', pale = '#c2ebf4', gold = '#ffcc55';
const muted = '#476477', blank = '#edf2f5', rule = '#bacad2';
const seq = (n, start=0) => Array.from({length:n}, (_,i) => i+start);
const end = a => a[a.length-1];
const num = n => n.toLocaleString('en-US');
const esc = s => String(s).replaceAll('&','&amp;').replaceAll('<','&lt;');
let parts;
function t(x,y,s,size=15,bold=false,anchor='start',fill=ink) {
    parts.push('<text x="'+x+'" y="'+y+'" font-size="'+size+'" text-anchor="'+anchor+'" fill="'+fill+'"'+
        (bold?' font-weight="bold"':'')+'>'+esc(s)+'</text>');
}
const mid = (x,y,s,size,bold,color) => t(x,y,s,size,bold,'middle',color);
const right = (y,s,size=15) => t(978,y,s,size,true,'end',blue);
const line = (x,y,x2,y2,c=rule,w=1,arrow=false) => parts.push(
    '<path d="M'+x+' '+y+'L'+x2+' '+y2+'" stroke="'+c+'" stroke-width="'+w+'"'+
    (arrow?' marker-end="url(#arrow)"':'')+'/>');
const arrow = (x,y,x2) => line(x,y,x2,y,muted,1.6,true);
function box(x,y,w,h,color) {
    parts.push('<rect x="'+x+'" y="'+y+'" width="'+w+'" height="'+h+'" fill="'+color+'"/>');
}
function begin(h,title,sub,desc,label='SMALL   /   ONE PASS') {
    parts = ['<svg xmlns="http://www.w3.org/2000/svg" width="1000" height="'+h+
        '" viewBox="0 0 1000 '+h+'" role="img" aria-labelledby="title desc">',
        '<title id="title">'+esc(title)+'</title><desc id="desc">'+esc(desc)+'</desc>',
        '<defs><marker id="arrow" viewBox="0 0 8 8" markerWidth="6" markerHeight="6" refX="7" refY="4" orient="auto">'+
        '<path d="M0 0L8 4L0 8Z" fill="'+muted+'"/></marker></defs>',
        '<g font-family="DejaVu Sans, sans-serif">'];
    box(0,0,1000,h,'white');
    t(22,31,title,21,true);
    right(30,label,14);
    t(22,58,sub,15,false,'start',muted);
}
function save(name) {
    parts.push('</g></svg>\n');
    writeFileSync(new URL(name+'.svg',here),parts.join('\n'));
}
function panel(family,c,y,total) {
    const key = family+'/'+c;
    assert.ok(pending.delete(key),key);
    parts.push('<g data-testcases="'+key+'">');
    line(22,y,978,y);
    t(22,y+24,c,17,true);
    right(y+24,total);
}
const close = () => parts.push('</g>');
function band(x,y,w,n,on,yes=gold,no=blank,h=20) {
    // One compound path per color keeps the SVG small even for 32-cell rows.
    box(x,y,w,h,no);
    const marks=[],ticks=[];
    for (let i=0;i<n;i++) {
        if (on(i)) marks.push('M'+(x+i*w/n)+' '+y+'h'+w/n+'v'+h+'h-'+w/n+'Z');
        if (i) ticks.push('M'+(x+i*w/n)+' '+y+'v'+h);
    }
    parts.push('<path fill="'+yes+'" d="'+marks.join('')+'"/>',
        '<path fill="none" stroke="'+muted+'" stroke-width=".75" d="M'+x+' '+y+'h'+w+'v'+h+'h-'+w+'Z'+ticks.join('')+'"/>');
}
function key(x,y,color,label) {
    box(x,y-12,17,13,color);
    t(x+24,y,label,14);
}
function strip(x,y,width,items,paint,size=15) {
    const step=width/items.length;
    items.forEach((p,i)=>{
        const color=paint(p,i);
        box(x+i*step,y,step-2,29,color);
        mid(x+(i+.5)*step-1,y+20,p,size,true,color===blue?'white':ink);
    });
}
const pos = [102,292,482,672,898];
function joins(y) {
    for (const x of pos.slice(0,3)) arrow(x+83,y,x+107);
    mid(785,y+6,'•••',16,false,muted);
}
function labels(y,names,xs=pos) {
    names.forEach((label,j)=>mid(xs[j],y,label,14,true,muted));
}

// runner/sparse_windows.c and workloads/generators/mmap_workload.c.
// The four indexed scans shuffle complete groups. Fixed stride shuffles region IDs.
const clusterStarts = [
    17589,28550,9383,29769,23499,11804,27642,27516,5833,1541,16395,20426,
    23450,21621,21195,24419,29926,11441,27064,18897,21393,20940,10444,6993
];
function clusterDetail(y) {
    t(22,y,'First 24 clusters in visit order',16,true);
    right(y,'Seed 42   /   random start 0–12   /   4 pages per cluster');
    t(22,y+28,'Visit',14,true, 'start',muted);
    t(22,y+90,'Page',14,true,'start',muted);
    t(22,y+108,'offset',14,true,'start',muted);
    t(22,y+191,'Start',14,true);
    for (const k of [0,4,8,12,15]) t(94,y+46+8*k,k,13,false,'end',muted);
    clusterStarts.forEach((p,j)=>{
        const x=120+36*j, start=p%16;
        assert.ok(start<=12);
        mid(x,y+28,j+1,14,false,muted);
        box(x-15,y+37,30,128,blank);
        box(x-15,y+37+8*start,30,32,gold);
        mid(x,y+191,start,15,true);
    });
    for (let k=0;k<=16;k++) line(105,y+37+8*k,963,y+37+8*k,k%4?'white':rule);
}
const sparse = [
    ['fixed_stride',8192,8192,[296328,224520,318856,524040,238920].map(p=>[p])],
    ['irregular',512,512,[17590,28549,9389,29774,16843].map(p=>[p])],
    ['clustered',512,2048,[...clusterStarts.slice(0,4),16840].map(p=>seq(4,p))],
    ['dispersed_intra_window',2048,6144,[[13827,13829,13833],[3264,3268,3279],
        [20865,20876,20879],[9952,9961,9966],[30067,30070,30077]]],
    ['variable_density',512,1920,[seq(2,26801),seq(4,14465),seq(8,7558),[31433],seq(8,21731)]]
];
begin(875,'Sparse reads in visit order','Each strip spans 16 pages. Read the marked pages from left to right, then jump to the next group.',
    'The first four and last groups show absolute file pages. A detail shows the first 24 four-page clusters. Their start offsets rise, fall and repeat.');
key(22,86,gold,'Read'); key(126,86,blank,'Skipped');
t(308,86,'Read the marker byte on each selected page.',15);
labels(116,['First group','Second','Third','Fourth','Last group']);
let sparseY=127;
sparse.forEach(([id,count,total,groups],i)=>{
    const y=sparseY;
    panel('sparse_access',id,y,num(count)+' groups   /   '+num(total)+' pages');
    joins(y+50);
    groups.forEach((g,j)=>{
        const x=pos[j], start=g[0]-g[0]%16;
        assert.ok(end(g)<start+16);
        band(x-80,y+40,160,16,k=>g.includes(start+k));
        const label=g.length===3 ? g.join('  ') : g.length===1 ? g[0] : g[0]+'–'+end(g);
        mid(x,y+85,label,g.length===3?14:15);
    });
    sparseY+=102;
    if (id==='clustered') {
        clusterDetail(y+119);
        sparseY+=227;
    }
    close();
});
save('sparse');

// runner/dense_windows.c. A full scan always consumes all 131,072 pages.
begin(533,'Dense sweeps across a 512 MiB file',
    'Each panel follows the reader through the first two 64-page spans and the final span of the file.',
    'The forward sweep ends on page 131071. The backward sweep ends on page 0. The shuffled scan ends on 131027.');
[
    ['forward','Read in ascending order',[[0,1,2,3,'…',63],[64,65,66,67,'…',127],[131008,131009,'…',131071]]],
    ['backward','Read in descending order',[[131071,131070,'…',131008],[131007,131006,'…',130944],[63,62,61,60,'…',0]]],
    ['shuffled','Permute each span',[[29,31,37,22,'…',40],[96,64,65,81,'…',125],[131055,131010,'…',131027]]]
].forEach(([id,note,orders],i)=>{
    const y=79+i*151;
    panel('dense_access',id,y,'131,072 pages');
    [0,1,2].forEach(j=>{
        const x=22+j*332, span=i===1?[2047,2046,0][j]:[0,1,2047][j];
        mid(x+146,y+52,'File pages '+(span*64)+'–'+(span*64+63),15,true,muted);
        strip(x,y+64,292,orders[j],(_,k)=>k===0?gold:pale);
    });
    arrow(318,y+78,347); mid(666,y+84,'•••',16);
    t(22,y+124,note+'.',16,true);
    right(y+124,'Last read   /   page '+end(end(orders)));
    close();
});
save('sweeps');

// Small, seed 42. One 16-page cell per reference window. In the interaction
// panels only, mark the boundary of a hypothetical window as wide as the run.
function drawRuns(family, samples) {
    const mixed=family==='interactions';
    begin(mixed?577:490,
        mixed?'Interactions between dense access and window placement':'Dense access with aligned clusters',
        mixed?'Each cell is 16 pages. The blue line marks a split if the window width equals the length of the run.':
              'Each cell is 16 pages. Every run starts at a multiple of its own length. Skip the gaps between runs.',
        'The first four regions and last region of each pass. Shuffling changes the order of reads within a run.');
    key(22,86,gold,'Read'); key(126,86,blank,'Skip');
    t(253,86,'Seed 42. Each row shows the selected pages in visit order.');
    labels(117,['Region 0','Region 1','Region 2','Region 3','Last region']);
    samples.forEach(([id,bases,order,finish],i)=>{
        const y=130+(mixed?148:118)*i, variable=id.startsWith('variable_density');
        const lengths=variable?[256,128,64,32,128]:[64,64,64,64,64];
        const stride=variable?512:256;
        panel(family,id,y,variable?'256 regions   /   30,720 pages':'512 regions   /   32,768 pages');
        joins(y+49);
        bases.forEach((base,j)=>{
            const offset=base%stride, n=lengths[j], x=pos[j]-80;
            band(x,y+39,160,stride/16,k=>k*16>=offset && k*16<offset+n);
            mid(pos[j],y+80,base+'–'+(base+n-1));
            if (mixed) {
                const left=n-base%n, boundary=x+160*(offset+left)/stride;
                if (left<n) line(boundary,y+34,boundary,y+64,blue,3);
                mid(pos[j],y+103,(left<n?left+' + '+(n-left):n)+' pages',14,true,blue);
            } else assert.equal(base%n,0);
        });
        const bottom=y+(mixed?132:105);
        t(22,bottom,order?'First eight reads    '+order.join('   '):'Ascending within each '+(variable?'run':'64-page run')+
            '    /    '+stride+' pages per region',15,false,'start',muted);
        right(bottom,'Last read   /   page '+(finish??end(bases)+end(lengths)-1));
        close();
    });
    save(mixed?'interactions':'clusters');
}
const starts=[192,448,640,896,130944], mixedStarts=[112,384,528,864,130880];
drawRuns('dense_access',[
    ['clustered',starts],
    ['shuffled_clusters',starts,[221,223,229,214,225,194,231,250],130973],
    ['variable_density',[256,896,1216,1856,130688]]
]);
drawRuns('interactions',[
    ['clustered_mixed_alignment',mixedStarts],
    ['shuffled_clusters_mixed_alignment',mixedStarts,[141,143,149,134,145,114,151,170],130909],
    ['variable_density_mixed_alignment',[48,832,1168,1920,130576]]
]);

// runner/sparse_dense.c. Both readers consume the same two ordered streams.
begin(438,'One mapping, two kinds of demand',
    '256 regions of 512 pages each. Every region visits eight 16-page windows. The reader touches 17,408 pages.',
    'Both examples start at page 128. Dense reads fill eight windows. Sparse reads wrap at the region boundary. '+
    'The first schedule switches twice and the second switches at every boundary.');
key(22,94,blue,'Dense   /   128 pages in a row');
key(526,94,gold,'Sparse   /   8 pages at stride 64');
band(22,109,448,32,i=>i>=8&&i<16,blue);
band(526,109,448,32,i=>i%4===0,gold);
t(22,151,'Offsets 128–255',14);
t(526,151,'Offsets 128, 192, 256, 320, 384, 448, 0, 64',14);
mid(500,180,'Each cell above represents a window. Each mark below represents a region in visit order.',14,false,muted);
for (const [j,name,switches,detail] of [
    [0,'sparse_dense_phased',2,'Visits 1–64 are dense, 65–192 are sparse and 193–256 are dense again.'],
    [1,'sparse_dense_interleaved',255,'Each dense region is followed by one sparse region. The order within each stream stays fixed.']]) {
    const y=202+j*115;
    panel('interactions',name,y,switches+' switches');
    for (let i=0;i<256;i++) {
        const dense=j?i%2===0:i<64||i>=192;
        box(22+i*3.734375,y+39,3.45,25,dense?blue:gold);
    }
    t(22,y+93,detail,15,false,'start',muted);
    close();
}
save('sparse_dense');

begin(377,'Do already mapped pages slow other readers?',
    'Four readers start together. Each reads all 128 pages of its slice, from left to right.',
    'Each slice has eight windows with pages 8 through 11 missing. The control separates the four page tables.',
    'ONE REGION   /   512 PAGES');
panel('interactions','contended_pte_holes',78,'32 windows per region');
key(22,134,blue,'Present PTE');
key(177,134,gold,'Missing PTE');
t(391,134,'One 16-page window of eight in each slice',14,true);
for(let i=0;i<16;i++) mid(412+34*i,159,i,12,false,muted);
for(let i=0;i<4;i++) {
    const y=167+29*i;
    t(22,y+16,'T'+i,15,true);
    t(88,y+16,'Pages '+128*i+'–'+(128*i+127),15);
    arrow(244,y+10,372);
    band(395,y,544,16,j=>j<8||j>=12,blue,gold);
}
line(22,294,978,294);
t(22,321,'Shared table',16,true);
t(22,348,'All four readers acquire the same PTE lock.',15);
t(517,321,'Independent tables',16,true);
t(517,348,'Each reader acquires a separate PTE lock.',15);
close();
save('contended_pte_holes');

// runner/placement.c. Tile permutations use the same Fisher-Yates order.
const perm=[15,1,5,9,2,6,10,3,7,11,12,0,4,14,13,8];
// Small pass 0, seed 42. Rows 0, 1 and the final row, in read order.
begin(826,'Four read orders on the same pages',
    'Seed 42. Each row has one 16-page span. All four patterns read the same pages, shown from left to right in access order.',
    'Every span crosses one aligned boundary. The first two and last rows illustrate a Small pass.');
key(22,87,gold,'Row offsets 0–15'); key(222,87,pale,'Row offsets 16–31');
t(478,87,'Numbers are zero-based file pages.');
[
    ['forward',[ // 77a1b57f748a8175
        [15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30],
        [66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81],
        [32708,32709,32710,32711,32712,32713,32714,32715,32716,32717,32718,32719,32720,32721,32722,32723],
    ]],
    ['reverse',[ // 440ddde6ec412375
        [30,29,28,27,26,25,24,23,22,21,20,19,18,17,16,15],
        [81,80,79,78,77,76,75,74,73,72,71,70,69,68,67,66],
        [32723,32722,32721,32720,32719,32718,32717,32716,32715,32714,32713,32712,32711,32710,32709,32708],
    ]],
    ['alternating',[ // 9b3b12f2372b2135
        [15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30],
        [81,80,79,78,77,76,75,74,73,72,71,70,69,68,67,66],
        [32723,32722,32721,32720,32719,32718,32717,32716,32715,32714,32713,32712,32711,32710,32709,32708],
    ]],
    ['shuffled',[ // b62dee0ffe3e23df
        [30,16,20,24,17,21,25,18,22,26,27,15,19,29,28,23],
        [80,78,77,70,69,74,67,68,79,73,71,72,81,76,66,75],
        [32720,32708,32713,32719,32722,32709,32715,32717,32710,32721,32711,32716,32723,32712,32718,32714],
    ]],
].forEach(([id,sample],i)=>{
    const y=107+179*i, stride=64, rows=32768/stride;
    panel('misaligned_window',id,y,rows+' rows   /   '+stride+' pages per row   /   '+num(rows*sample[0].length)+' pages read');
    sample.forEach((pages,j)=>{
        const top=y+[36,71,136][j];
        t(22,top+20,'Row '+[0,1,rows-1][j],15,true);
        strip(123,top,53.5*pages.length,pages,p=>p%stride<16?gold:pale,j===2?12:15);
    });
    mid(145,y+120,'•••',15,false,muted);
    close();
});
save('misaligned');

// runner/normal_tiles.c. Each cell below is a tile, not a single page.
begin(753,'One selected tile per raster row',
    'The reader advances by 256 pages per row. Each cell is a 16-page tile. Labels give the selected file pages.',
    'The pass visits 128 rows. The first three schedules change page order, the fourth changes column, and the last varies coverage.');
key(22,86,gold,'Read'); key(129,86,blank,'Skip'); key(235,86,pale,'Unused part of the selected tile');
labels(118,['Row 0','Row 1','Row 2','Row 3','Row 127']);
const firstColumn=[0,256,512,768,32512];
[
    ['tile_column',firstColumn,'Read forward and sum one marker byte per page.'],
    ['reverse_tile',firstColumn,'Read backward inside each tile. The next row still follows in file order.'],
    ['shuffled_tile',firstColumn,'First tile    '+perm.join('   ')+'      /      Reshuffle for each row.'],
    ['irregular_tiles',[192,464,656,944,32640],'Read forward in columns 12, 13, 9, 11, …, 8. Leave column 15 untouched.'],
    ['variable_density',[0,257,518,773,32512],'Read forward. The first four tiles supply 16, 12, 8 and 4 pages.']
].forEach(([id,bases,note],i)=>{
    const y=130+123*i;
    panel('normal',id,y,'128 rows   /   '+(i===4?'1,280':'2,048')+' pages');
    joins(y+50);
    bases.forEach((base,j)=>{
        const x=pos[j]-80, column=Math.floor((base%256)/16), n=i===4?[16,12,8,4,16][j]:16;
        band(x,y+40,160,16,k=>k===column,n===16?gold:pale);
        if (n<16) box(x+column*10+.5,y+40+(base%16)*1.25,9,n*1.25,gold);
        const last=base+n-1;
        mid(pos[j],y+82,i===1?last+' → '+base:i===2?['15 … 8','270 … 265','525 … 514','772 … 779','32515 … 32524'][j]:base+' → '+last,15);
    });
    t(22,y+108,note,15,false,'start',muted);
    close();
});
save('tiles');

// First window visits and window-zero page order from seed-42 exec_profile paths.
// The order of launches is shuffled separately for each pass.
begin(770,'The same code file in fresh address spaces',
      'All commands visit eight shared windows first. Later windows depend on the command path.',
      'Eight first-visit sequences and their demand within window zero. Every launch starts with an empty table.');
panel('normal','repeated_exec',76,'32 launches   ·   8 commands, 4 launches each');
key(24,129,blue,'Shared initial windows');
key(288,129,gold,'Later first visits');
const firstVisits = [
    [4,2,12,1,6,7,3,10,15,8,0,9,14,11,13,5],
    [4,2,12,1,6,7,3,10,11,9,13,5,0,14,8,15],
    [4,2,12,1,6,7,3,10,8,5,11,15,9,14,0,13],
    [4,2,12,1,6,7,3,10,9,14,11,5,8,13,15,0],
    [4,2,12,1,6,7,3,10,8,15,0,13,14,5,9,11],
    [4,2,12,1,6,7,3,10,8,9,0,13,14,11,5,15],
    [4,2,12,1,6,7,3,10,14,8,5,0,11,13,9,15],
    [4,2,12,1,6,7,3,10,0,5,9,14,8,15,11,13]
];
firstVisits.forEach((windows,i)=>{
    const y=142+34*i;
    t(23,y+20,'Command '+i,14,true);
    strip(139,y,837,windows,(_,j)=>j<8?blue:gold,14);
});
t(23,443,'Page demand within window 0 (16 pages)',16,true);
key(24,470,blue,'Shared routine');
key(243,470,gold,'Command path');
key(471,470,blank,'Unused code');
t(738,470,'Order within this window',14,true);
const commands = [[14,1,8],[9,14,0,8],[5,9,1,11,10,8],[8],
                  [0,13,15,11,10,14,9,8],[10,0,11,4,6,8],[11,8],[11,0,3,12,8]];
commands.forEach((pages,i)=>{
    const y=480+32*i;
    t(23,y+20,'Command '+i,14,true);
    strip(139,y,576,seq(16),p=>p===8?blue:pages.includes(p)?gold:blank,14);
    t(738,y+20,pages.join(' → '),13);
});
t(23,755,'The parent waits for each child to exit. The next child reuses the cached file pages and builds its own PTEs.',15);
close();
save('repeated-exec');

// Initial state from runner/partial_windows.c and generators/cache_residency.h.
// Low bit is the first page. Store four (PTE) or five (cache) groups and the last.
// The groups capture a complete variable_occupancy or variable_residency cycle.
const present = [
    ['single_hole',         'fefffefffefffefffeff',2048],
    ['random_holes',        '7fffbfffdfffffeffeff',2048],
    ['contiguous_holes',    'f0fff0fff0fff0fff0ff',8192],
    ['dispersed_holes',     '57fbeeedd6fbfeb5bd7e',8192],
    ['variable_occupancy',  '57fbf0fffeff0000b77d',12800]
];
// Small, Standard mode, pass 1. Seed 42 selects 12 cached pages per window.
const cached = [
    ['prefix_residency', '0fff0fff0fff0fff0fff0fff', 960],
    ['suffix_residency', 'fff0fff0fff0fff0fff0fff0', 960],
    ['center_residency', '3ffc3ffc3ffc3ffc3ffc3ffc', 960],
    ['dispersed_residency', '777777777777777777777777', 960],
    ['random_residency', 'ffd4b77bdf5dfb9beabffe7c', 960],
    ['variable_residency', '71d4ffff00002430df5d0000', 640],
    ['phased_residency', 'df5ddbbbf677ba7f5df7ffff', 640]
];
// The number of cached quarters across all 80 windows of the same pass.
const series = [
    '24013410230342103421301243014201423140234231014023241034201330124031420324132410',
    '33333333333333330000000000000000222222222222222211111111111111114444444444444444'
];
for (const cache of [false,true]) {
    const family=cache?'partial_cache_residency':'redundant_scanning';
    const n=cache?1280:32768, centers=cache?[86,240,394,548,702,914]:pos;
    const groupNames=centers.map((x,i)=>{
        const base=x===end(centers)?n-16:16*i;
        return base+'–'+(base+15);
    });
    begin(cache?990:791,cache?'Same page order, different file cache contents':'Same page order, different initial mappings',
        cache?'Standard, first pass, seed 42. All file PTEs start absent. Colors show the cache before the first read.':
        'First pass, seed 42. All file pages start in cache. Colors show initial PTEs.',
        'Read every cell, including the gaps in the initial state. The middle windows continue in ascending order.');
    key(22,88,pale,cache?'Initially cached':'PTE present');
    key(202,88,gold,cache?'Initially uncached':'PTE missing');
    t(430,88,'The reader visits every page, in order.',15,true);
    labels(122,groupNames,centers);
    (cache?cached:present).forEach(([id,hex,total],i)=>{
        const y=135+i*91;
        panel(family,id,y,num(total)+(cache?' cached pages at start':' missing PTEs at start'));
        const masks=hex.match(/..../g).map(h=>parseInt(h,16));
        assert.equal(masks.length,centers.length);
        masks.forEach((m,j)=>{
            const x=centers[j], half=cache?64:80;
            band(x-half,y+37,2*half,16,k=>m&(1<<k),pale,gold,22);
            const count=seq(16).filter(k=>m&(1<<k)).length;
            mid(x,y+79,cache?count+' cached':(16-count)+' missing',14,false,muted);
            if (j===masks.length-2) mid((x+end(centers))/2,y+54,'•••',16);
            else if (j<masks.length-2) arrow(x+half+3,y+48,centers[j+1]-half-3);
        });
        close();
    });
    if (cache) {
        line(22,773,978,773);
        t(22,800,'Initial residency in all 80 windows',16,true);
        right(800,'0%   /   25%   /   50%   /   75%   /   100%',14);
        series.forEach((sequence,i)=>{
            const y=812+48*i;
            t(22,y+22,i?'Phased':'Variable',15,true);
            assert.equal(sequence.length,80);
            for (let j=0;j<80;j++) {
                const x=139+10.5*j;
                box(x,y,9.5,32,gold);
                box(x,y+32-sequence[j]*8,9.5,sequence[j]*8,blue);
            }
        });
    } else {
        line(22,591,978,591);
        t(22,617,'Random holes across a Quick measurement',16,true);
        right(617,'Pages 0–15 of each pass');
        [0x7fff,0x6d7f,0x3933,0xfefb].forEach((mask,i)=>{
            const x=125+250*i, holes=seq(16).filter(k=>!(mask&(1<<k))).length;
            band(x-96,635,192,16,k=>mask&(1<<k),pale,gold,24);
            mid(x,687,'Pass '+(i+1)+'   /   '+holes+(holes===1?' hole':' holes'),15,true);
        });
    }
    const y=cache?915:716;
    line(22,y,978,y);
    t(22,y+27,'Page 0',16,true); arrow(98,y+21,246);
    mid(497,y+27,'Sum the first byte of each page.',16,true);
    arrow(747,y+21,841); right(y+27,'Page '+(n-1),16);
    mid(500,y+58,'Finish after '+num(n/16)+' windows   /   '+num(n)+' values',15,true,muted);
    save(cache?'cache':'ptes');
}

// The single-hole scan uses the same initial PTEs and demand at every order.
begin(467,'One hole per window, four file folio sizes',
    'The reader visits pages 0–63 in order. Each group of 16 pages starts with one missing PTE.',
    'Dark outlines enclose individual folios. The four missing PTEs are at pages 8, 24, 40 and 56.');
key(22,88,pale,'PTE present');
key(202,88,gold,'PTE missing');
key(392,88,blue,'Folio boundary');
labels(121,['0–15','16–31','32–47','48–63'],[140,380,620,860]);
for (const [i,order] of [0,2,4,6].entries()) {
    const y=134+i*82, span=1<<order;
    parts.push('<g data-testcases="redundant_scanning/single_hole" data-folio-order="'+order+'">');
    line(22,y,978,y);
    t(22,y+24,'single_hole   /   order '+order,17,true);
    right(y+24,span+(span===1?' page per folio':' pages per folio'));
    band(20,y+35,960,64,p=>p%16===8,gold,pale,28);
    for (let p=0;p<64;p+=span) {
        parts.push('<rect x="'+(20+p*15)+'" y="'+(y+35)+'" width="'+(span*15)+
            '" height="28" fill="none" stroke="'+blue+'" stroke-width="2.5"/>');
    }
    close();
}
save('folio_orders');

// The paired runner alternates layout order. Show repetition 1, pass 0.
// Work symbols indicate demand, never measured duration or simultaneous service.
begin(973,'Four workers, two layouts, the same work',
    'First run regions 0–31 with a shared table per region. Repeat with four independent tables per region.',
    'Each row of symbols belongs to one worker. Dense and sparse roles repeat for 32 regions. The totals are per layout.');
box(22,78,32,23,blue); mid(38,95,'D',15,true,'white');
t(65,95,'Dense     Read all 128 pages of the slice in ascending order.');
box(22,110,32,23,gold); mid(38,127,'S',15,true);
t(65,127,'Sparse    Read only the first page of the slice.');
t(22,157,'Each column is one region. A vertical line marks a start barrier. Numbers give planned delays in µs.',15,false,'start',muted);
const ranks = [[3,0,2,1],[2,3,1,0],[0,1,3,2],[1,2,0,3],[2,0,3,1]];
const lanes = [352,468,584,700,906];
labels(188,['Region 0','Region 1','Region 2','Region 3','Region 31'],lanes);
[
    ['mixed_readers',3,'Start together each region.','Full 128-page slices.'],
    ['dense_readers',4,'Four full scans.','Start together each region.'],
    ['restricted_sparse',3,'One-page VMAs limit the','sparse mappings (S*).'],
    ['asymmetric_readers',1,'Three sparse readers.','Full 128-page slices.'],
    ['staggered_readers',3,'Wait after each barrier.','Rotate the four start slots.'],
    ['free_running_readers',3,'Start together only once.','Then advance independently.']
].forEach(([id,d,note,note2],i)=>{
    const y=200+128*i;
    const c=32*(128*d+(4-d));
    panel('pte_lock_contention',id,y,'Per layout    '+num(c)+' pages');
    t(22,y+62,note,15); t(22,y+85,note2,15);
    lanes.forEach((x,j)=>{
        if (i!==5||j===0) line(x-43,y+35,x-43,y+117,ink,3);
        for (let k=0;k<4;k++) {
            const top=y+37+20*k, dense=k<d;
            if (!j) mid(x-71,top+14,'T'+k,13,true,muted);
            box(x-36,top,72,18,dense?blue:gold);
            const role=dense?'D':i===2?'S*':'S';
            mid(x,top+14,role+(i===4?'  +'+ranks[j][k]:''),14,true,dense?'white':ink);
            if (j<3) arrow(x+40,top+9,x+65);
            if (j===3) mid(803,top+14,'•••',14,false,muted);
        }
    });
    close();
});
save('readers');
begin(322,'Whole application commands',
    'Each repetition measures one make process and its children. The same build serves all repetitions.',
    'A full build and warmups precede timing. The runner checks unchanged kernel artifacts or Git test results after each command.',
    'APPLICATIONS');
[
    ['kernel_rebuild','5 warmups','Linux defconfig build','make -jN','Check source, objects and images'],
    ['git_test_suite','1 warmup','Git 2.43.0 build','make -jN test','Check scripts and test outcomes']
].forEach(([id,warmups,build,command,check],i)=>{
    const y=78+119*i;
    panel('applications',id,y,'N = available CPUs by default');
    [[22,284,pale,build,warmups+' after the build'],
     [351,258,gold,command,'Timed once per repetition'],
     [654,324,blank,check,'Outside the timed interval']].forEach(([x,w,color,title,sub])=>{
        box(x,y+39,w,61,color);
        mid(x+w/2,y+63,title,15,true);
        mid(x+w/2,y+85,sub,14,false,muted);
    });
    arrow(312,y+70,344);
    arrow(615,y+70,647);
    close();
});
save('applications');
// The etcd traffic diagram is maintained separately.
const etcd = readFileSync(new URL('etcd.svg',here),'utf8');
assert.match(etcd,/data-testcases="applications\/etcd"/);
assert.ok(pending.delete('applications/etcd'));
assert.deepEqual([...pending],[],'Missing testcase illustrations');
