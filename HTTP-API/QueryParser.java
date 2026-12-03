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

/** One JSON string per line, one JSON response per line. ARQ parses, PSParQL counts. */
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

    private static List<List<String>> parse(String text) {
        Query q = QueryFactory.create(text, Syntax.syntaxSPARQL_11);
        require(q.isSelectType() && !q.isDistinct() && !q.isReduced() && !q.hasDatasetDescription()
                && !q.hasLimit() && !q.hasOffset() && !q.hasOrderBy() && !q.hasHaving()
                && q.getGroupBy().isEmpty() && !q.hasValues(), "Expected a plain SELECT or COUNT(*)");
        if (q.hasAggregators() || !q.getProject().getExprs().isEmpty()) {
            require(q.getProjectVars().size() == 1 && q.getAggregators().size() == 1,
                    "Only COUNT(*) is supported");
            Expr e = q.getProject().getExpr(q.getProjectVars().get(0));
            require(e instanceof ExprAggregator && ((ExprAggregator)e).getAggregator().getClass() == AggCount.class,
                    "Only COUNT(*) is supported");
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
        return result;
    }

    public static void main(String[] args) throws IOException {
        BufferedReader input = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.UTF_8));
        PrintWriter output = new PrintWriter(new OutputStreamWriter(System.out, StandardCharsets.UTF_8), true);
        for (String line; (line = input.readLine()) != null;) {
            Map<String,Object> reply = new HashMap<>();
            try {
                reply.put("patterns", parse(JSON.readValue(line, String.class)));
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
