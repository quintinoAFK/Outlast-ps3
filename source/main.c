rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_POS, 0,
                         offset + 0,
                         sizeof(Vertex), 3,
                         GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);

rsxBindVertexArrayAttrib(ctx, GCM_VERTEX_ATTRIB_COLOR0, 0,
                         offset + 12,
                         sizeof(Vertex), 4,
                         GCM_VERTEX_DATA_TYPE_F32, GCM_LOCATION_RSX);
