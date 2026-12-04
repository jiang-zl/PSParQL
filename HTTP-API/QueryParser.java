import com.fasterxml.jackson.databind.ObjectMapper;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import org.apache.jena.atlas.io.IndentedLineBuffer;
import org.apache.jena.graph.*;
import org.apache.jena.query.*;
import org.apache.jena.riot.out.NodeFormatterNT;
import org.apache.jena.sparql.core.*;
import org.apache.jena.sparql.expr.*;
import org.apache.jena.sparql.expr.aggregate.AggCount;
import org.apache.jena.sparql.syntax.*;

/** One JSON string per line. ARQ supplies the BGP and ordered SELECT projection. */
public final class QueryParser {
    private static final ObjectMapper JSON = new ObjectMapper();
    private static final NodeFormatterNT NT = new NodeFormatterNT();

    private static void require(boolean ok, String message) {
        if (!ok) throw new IllegalArgumentException(message);
    }

    private static void collect(Element e, Set<Triple> triples) {
        if (e instanceof ElementGroup) {
            for (Element child : ((ElementGroup)e).getElements()) collect(child, triples);
        } else if (e instanceof ElementPathBlock) {
            for (TriplePath path : ((ElementPathBlock)e).getPattern()) {
                require(path.isTriple(), "Property paths are unsupported");
                triples.add(path.asTriple());
            }
        } else if (e instanceof ElementTriplesBlock) {
            triples.addAll(((ElementTriplesBlock)e).getPattern().getList());
        } else throw new IllegalArgumentException("Expected a basic graph pattern");
    }

    private static String term(Node node, Map<Node,String> variables) {
        if (node.isVariable() || node.isBlank())
            return variables.computeIfAbsent(node, n -> "?v" + variables.size());
        require(node.isURI() || node.isLiteral(), "Unsupported RDF term");
        IndentedLineBuffer out = new IndentedLineBuffer();
        NT.format(out, node);
        return out.asString();
    }

    private static Map<String,Object> parse(String text) {
        Query q = QueryFactory.create(text, Syntax.syntaxSPARQL_11);
        require(q.isSelectType() && !q.isReduced() && !q.hasDatasetDescription()
                && !q.hasOrderBy() && !q.hasHaving() && q.getGroupBy().isEmpty() && !q.hasValues(),
                "Expected SELECT over one basic graph pattern");
        boolean countStar = q.hasAggregators();
        if (countStar) {
            require(q.getProjectVars().size() == 1 && q.getAggregators().size() == 1,
                    "Only COUNT(*) is supported");
            Expr e = q.getProject().getExpr(q.getProjectVars().get(0));
            require(e instanceof ExprAggregator && ((ExprAggregator)e).getAggregator().getClass() == AggCount.class,
                    "Only COUNT(*) is supported");
            require(!q.isDistinct() && !q.hasLimit() && !q.hasOffset(), "Expected an unmodified COUNT(*)");
        }
        Set<Triple> triples = new LinkedHashSet<>();
        collect(q.getQueryPattern(), triples);
        require(!triples.isEmpty() && triples.size() <= 128, "Expected 1 to 128 distinct triple patterns");
        Set<Node> connected = new HashSet<>();
        connected.add(triples.iterator().next().getSubject());
        int previous;
        do {
            previous = connected.size();
            for (Triple t : triples)
                if (connected.contains(t.getSubject()) || connected.contains(t.getObject())) {
                    connected.add(t.getSubject());
                    connected.add(t.getObject());
                }
        } while (previous != connected.size());
        Map<Node,String> vars = new HashMap<>();
        List<List<String>> result = new ArrayList<>();
        for (Triple t : triples) {
            require(connected.contains(t.getSubject()), "Disconnected patterns are unsupported");
            require(t.getPredicate().isURI(), "Predicates must be fixed IRIs");
            require(!t.getSubject().isLiteral(), "Literal subject is unsupported");
            result.add(Arrays.asList(term(t.getSubject(), vars), term(t.getPredicate(), vars), term(t.getObject(), vars)));
        }
        Map<String,String> columns = new LinkedHashMap<>();
        for (String name : q.getResultVars()) {
            Var output = Var.alloc(name);
            Expr expr = q.getProject().getExpr(output);
            if (!countStar) {
                require(expr == null || expr.isVariable(), "SELECT supports variables and variable aliases");
                Var input = expr == null ? output : expr.asVar();
                String role = vars.get(input);
                columns.put(name, role != null ? role : columns.get(input.getVarName()));
            } else columns.put(name, null);
        }
        Map<String,Object> parsed = new LinkedHashMap<>();
        parsed.put("patterns", result);
        parsed.put("columns", columns);
        parsed.put("count_star", countStar);
        parsed.put("distinct", q.isDistinct());
        parsed.put("offset", q.hasOffset() ? q.getOffset() : 0L);
        parsed.put("limit", q.hasLimit() ? Long.valueOf(q.getLimit()) : null);
        return parsed;
    }

    public static void main(String[] args) throws IOException {
        BufferedReader input = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
        PrintWriter output = new PrintWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8), true);
        for (String line; (line = input.readLine()) != null;) {
            Map<String,Object> reply = new HashMap<>();
            try {
                reply = parse(JSON.readValue(line, String.class));
            } catch (QueryException e) {
                reply.put("code", "INVALID_SPARQL");
                reply.put("message", e.getMessage());
            } catch (IllegalArgumentException e) {
                reply.put("code", "UNSUPPORTED_QUERY");
                reply.put("message", e.getMessage());
            }
            output.println(JSON.writeValueAsString(reply));
        }
    }
}
