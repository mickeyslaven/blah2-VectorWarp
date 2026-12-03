#pragma once
static constexpr char producerGuidedScatterSource[]=R"glsl(#version 450
layout(local_size_x=128) in;
struct Row {
    uint bank;
    uint firstPoint;
    uint activeFirst;
    uint activeCount;
    uint sampleRowBase;
};
layout(std430, binding=0) readonly buffer Projected { uint words[]; } projected;
layout(std430, binding=1) readonly buffer Rows { Row items[]; } rows;
layout(std430, binding=2) readonly buffer Active { uint column[]; } activeColumns;
layout(std430, binding=3) writeonly buffer Samples { uvec4 values[]; } guided;
layout(std430, binding=4) buffer Refusals { uint count; uint firstPoint; } refused;
layout(push_constant) uniform Parameters { uint columns; uint rowCount; uint activeBase[3]; uint denseMask; } pc;

void main() {
    uint rowIndex=gl_WorkGroupID.x;
    if (rowIndex>=pc.rowCount) return;
    Row row=rows.items[rowIndex];
    uint depth=2u<<row.bank;
    for (uint i=gl_LocalInvocationID.x;i<row.activeCount;i+=gl_WorkGroupSize.x) {
        uint ordinal=row.activeFirst+i;
        uint cell=(pc.denseMask&(1u<<row.bank))!=0u ? ordinal :
                   activeColumns.column[pc.activeBase[row.bank]+ordinal];
        uint column=cell%pc.columns;
        uint firstPoint=row.firstPoint+i*depth;
        for (uint age=0;age<depth;++age) {
            uint point=firstPoint+age;
            uint word=point*6u;
            uvec4 value=uvec4(projected.words[word],projected.words[word+1u],
                               projected.words[word+2u],projected.words[word+3u]);
            bool nonfinite=((value.y&0x7ff00000u)==0x7ff00000u ||
                            (value.w&0x7ff00000u)==0x7ff00000u);
            if (projected.words[word+4u]!=0u || projected.words[word+5u]!=0u || nonfinite) {
                atomicAdd(refused.count,1u);
                atomicMin(refused.firstPoint,point);
            } else {
                guided.values[row.sampleRowBase+age*pc.columns+column]=value;
            }
        }
    }
}
)glsl";
